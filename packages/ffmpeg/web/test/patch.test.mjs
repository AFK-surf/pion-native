// Partial re-encode ("only-touched") exports in a real browser: re-encodes only modified spans
// (overlays, PiP, transitions, fades, per-part changes) and copies untouched GOPs verbatim.

import assert from 'node:assert/strict';
import { execFile } from 'node:child_process';
import { createHash } from 'node:crypto';
import { copyFile, link, mkdir, mkdtemp, readFile, rename, rm, stat, writeFile } from 'node:fs/promises';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import { after, before, test } from 'node:test';
import { promisify } from 'node:util';
import { launch } from './chrome.mjs';
import { serve } from '../serve.mjs';
import { COPY, STEP } from '../src/ffmpeg.js';
import { openOutput } from '../src/files.js';
import { engineInNode, Film } from './node.mjs';

const run = promisify(execFile);
const ffmpeg = (...args) => run('ffmpeg', ['-v', 'error', '-y', ...args], { encoding: 'buffer', maxBuffer: 1 << 29 });
const S = 1e6;
const [W, H, FPS] = [320, 180, 25];
const FRAME_BYTES = (W * H * 3) / 2;

let dir, server, chrome, page;
const at = (name) => join(dir, name);
let outSeq = 0;

function sha256(buf) {
  return createHash('sha256').update(buf).digest('hex');
}

/** Extracts raw yuv420p frames from an MP4 via FFmpeg without color-space re-scaling. */
async function rawFrames(path) {
  const { stdout } = await ffmpeg('-xerror', '-i', path, '-map', '0:v:0', '-fps_mode', 'passthrough', '-pix_fmt', 'yuv420p', '-f', 'rawvideo', '-');
  assert.equal(stdout.length % FRAME_BYTES, 0, `${path}: unexpected raw byte length ${stdout.length}`);
  const count = stdout.length / FRAME_BYTES;
  return Array.from({ length: count }, (_, i) => stdout.subarray(i * FRAME_BYTES, (i + 1) * FRAME_BYTES));
}

/** Returns per-frame PTS (seconds) and VUI colour tags via ffprobe. */
async function frameMeta(path) {
  const { stdout } = await run('ffprobe', [
    '-v', 'error', '-select_streams', 'v:0',
    '-show_entries', 'frame=pts_time,color_range,color_space,color_primaries,color_transfer',
    '-of', 'json', path,
  ], { maxBuffer: 1 << 27 });
  return JSON.parse(stdout).frames;
}

/** Computes PSNR (dB) between two equal-length raw yuv420p buffers. */
function psnr(a, b) {
  let mse = 0;
  for (let i = 0; i < a.length; i++) {
    const d = a[i] - b[i];
    mse += d * d;
  }
  mse /= a.length;
  return mse === 0 ? Infinity : 10 * Math.log10((255 * 255) / mse);
}

/** Computes mean abs Y/U/V difference on an interior band (avoiding overlay region) between two yuv420p frames. */
function seamDiff(a, b) {
  const ySize = W * H;
  const uvSize = ySize / 4;
  const meanOf = (off, len) => {
    let sum = 0;
    for (let i = 0; i < len; i++) sum += Math.abs(a[off + i] - b[off + i]);
    return sum / len;
  };
  return {
    y: meanOf(0, ySize),
    u: meanOf(ySize, uvSize),
    v: meanOf(ySize + uvSize, uvSize),
  };
}

/** Returns the maximum timestamp skew (seconds) between interleaved video and audio packets in file byte order. */
async function maxAvInterleaveSkewSec(path) {
  const { stdout } = await run('ffprobe', [
    '-v', 'error', '-show_packets', '-show_entries', 'packet=codec_type,pts_time,pos',
    '-of', 'json', path,
  ], { maxBuffer: 1 << 27 });
  const pkts = JSON.parse(stdout).packets
    .filter((p) => (p.codec_type === 'video' || p.codec_type === 'audio') && p.pos !== undefined && p.pts_time !== undefined)
    .map((p) => ({ type: p.codec_type, pts: Number(p.pts_time), pos: Number(p.pos) }))
    .filter((p) => Number.isFinite(p.pts) && Number.isFinite(p.pos))
    .sort((a, b) => a.pos - b.pos);
  let lastV = null;
  let lastA = null;
  let maxSkew = 0;
  for (const p of pkts) {
    if (p.type === 'video') lastV = p.pts;
    else lastA = p.pts;
    if (lastV !== null && lastA !== null) {
      const skew = Math.abs(lastV - lastA);
      if (skew > maxSkew) maxSkew = skew;
    }
  }
  assert.ok(lastV !== null && lastA !== null, `${path}: expected both video and audio packets`);
  return maxSkew;
}

/** Checks Chrome `<video>` playback + 10 seeks around seams without decode errors. */
async function playAndSeekInChrome(mp4Name, seekTimes) {
  return page.run(async (mp4Name, seekTimes) => {
    const v = document.createElement('video');
    v.muted = true;
    v.playsInline = true;
    v.preload = 'auto';
    v.src = `/media/${mp4Name}`;
    document.body.appendChild(v);
    try {
      await new Promise((resolve, reject) => {
        v.onloadedmetadata = resolve;
        v.onerror = () => reject(new Error(`load error: ${v.error?.message || v.error?.code}`));
      });
      if (!Number.isFinite(v.duration) || v.duration <= 0) throw new Error(`bad duration ${v.duration}`);
      v.playbackRate = 4;
      await v.play();
      await new Promise((resolve, reject) => {
        const t = setTimeout(() => reject(new Error('play timeout')), 20_000);
        v.onended = () => { clearTimeout(t); resolve(); };
        v.onerror = () => { clearTimeout(t); reject(new Error(`play error: ${v.error?.message || v.error?.code}`)); };
      });
      for (const s of seekTimes) {
        await new Promise((resolve, reject) => {
          const t = setTimeout(() => reject(new Error(`seek ${s} timeout`)), 8_000);
          v.onseeked = () => { clearTimeout(t); resolve(); };
          v.onerror = () => { clearTimeout(t); reject(new Error(`seek ${s} error: ${v.error?.message || v.error?.code}`)); };
          v.currentTime = Math.min(Math.max(0, s), Math.max(0, v.duration - 0.05));
        });
        if (v.readyState < 2 || v.videoWidth === 0) throw new Error(`seek ${s}: blank video`);
      }
      return { ok: true, duration: v.duration, width: v.videoWidth, height: v.videoHeight };
    } finally {
      v.pause();
      v.removeAttribute('src');
      v.load();
      v.remove();
    }
  }, mp4Name, seekTimes);
}

/** Verifies FFmpeg can seek to each timestamp and decode cleanly with -xerror. */
async function ffmpegSeeks(path, seekTimes) {
  for (const s of seekTimes) {
    const { stderr } = await ffmpeg('-xerror', '-ss', String(s), '-i', path, '-frames:v', '3', '-f', 'null', '-');
    assert.equal(stderr.toString(), '', `${path} seek ${s}s had ffmpeg errors`);
  }
}

const SHARED_WAIT_MS = 180_000;
const BASE_FILES = [
  'clip-a.mp4', 'clip-b.mp4', 'static-709.mp4', 'pip-small.mp4', 'bgm.m4a',
  'clip-a.mkv', 'faststart.mp4', 'truncated.mp4', 'truncated.mkv', 'truncated-mdat.mp4',
];

async function pathExists(path) {
  try {
    await stat(path);
    return true;
  } catch (error) {
    if (error.code === 'ENOENT') return false;
    throw error;
  }
}

async function acquireSharedLock(lock, pidTmp) {
  await writeFile(pidTmp, `${process.pid}\n`);
  try {
    await link(pidTmp, lock);
    return true;
  } catch (error) {
    if (error.code === 'EEXIST') return false;
    throw error;
  } finally {
    await rm(pidTmp, { force: true }).catch(() => {});
  }
}

function isProcessGone(pid) {
  try {
    process.kill(pid, 0);
    return false;
  } catch (error) {
    return error.code === 'ESRCH';
  }
}

async function readLockPid(lock) {
  try {
    const text = (await readFile(lock, 'utf8')).trim();
    if (!/^\d+$/.test(text)) return null;
    const pid = Number(text);
    return Number.isSafeInteger(pid) && pid > 0 ? pid : null;
  } catch (error) {
    if (error.code === 'ENOENT') return null;
    throw error;
  }
}

async function writeFailedOnce(failed, message) {
  try {
    await writeFile(failed, message.slice(0, 2000), { flag: 'wx' });
  } catch (error) {
    if (error.code !== 'EEXIST') throw error;
  }
}

/** Builds read-only fixtures once across concurrent workers when SHARED_DIR is set, then links them into dir. */
async function ensureSharedFiles(tag, fileNames, buildFn) {
  const sharedDir = process.env.SHARED_DIR;
  if (!sharedDir) {
    await buildFn(dir);
    return;
  }
  const base = join(sharedDir, tag);
  const ready = `${base}.ready`;
  const failed = `${base}.failed`;
  const lock = `${base}.lock`;
  const pidTmp = `${base}.pid-${process.pid}`;
  const tmp = `${base}.tmp-${process.pid}`;
  const deadline = Date.now() + SHARED_WAIT_MS;
  while (true) {
    if (await pathExists(ready)) break;
    if (await pathExists(failed)) {
      const reason = await readFile(failed, 'utf8').catch(() => 'unknown error');
      throw new Error(`shared fixture ${tag} failed: ${reason}`);
    }
    if (await acquireSharedLock(lock, pidTmp)) {
      try {
        if (await pathExists(ready)) break;
        if (await pathExists(failed)) {
          const reason = await readFile(failed, 'utf8').catch(() => 'unknown error');
          throw new Error(`shared fixture ${tag} failed: ${reason}`);
        }
        await rm(tmp, { recursive: true, force: true });
        await mkdir(tmp, { recursive: true });
        await buildFn(tmp);
        for (const name of fileNames) {
          const st = await stat(join(tmp, name));
          if (st.size === 0) throw new Error(`shared fixture ${tag}/${name} is empty`);
        }
        await rm(base, { recursive: true, force: true });
        await rename(tmp, base);
        await writeFile(ready, 'ok\n');
        break;
      } catch (error) {
        await rm(tmp, { recursive: true, force: true }).catch(() => {});
        await writeFailedOnce(failed, String(error?.stack ?? error)).catch(() => {});
        throw error;
      } finally {
        await rm(lock, { force: true }).catch(() => {});
      }
    }
    const ownerPid = await readLockPid(lock);
    if (ownerPid !== null && isProcessGone(ownerPid)) {
      if (await pathExists(ready)) break;
      if (await pathExists(failed)) {
        const reason = await readFile(failed, 'utf8').catch(() => 'unknown error');
        throw new Error(`shared fixture ${tag} failed: ${reason}`);
      }
      if ((await readLockPid(lock)) === ownerPid) {
        await writeFailedOnce(failed, `owner process ${ownerPid} exited before completing ${tag}`).catch(() => {});
        await rm(`${base}.tmp-${ownerPid}`, { recursive: true, force: true }).catch(() => {});
        await rm(lock, { force: true }).catch(() => {});
        const reason = await readFile(failed, 'utf8').catch(() => `owner process ${ownerPid} exited`);
        throw new Error(`shared fixture ${tag} failed: ${reason}`);
      }
    }
    if (Date.now() >= deadline) throw new Error(`timed out waiting for shared fixture ${tag}`);
    await new Promise((resolve) => setTimeout(resolve, 50));
  }
  for (const name of fileNames) {
    const src = join(base, name);
    const dst = at(name);
    try {
      await link(src, dst);
    } catch (error) {
      if (error.code === 'EEXIST') continue;
      if (error.code === 'EXDEV' || error.code === 'EPERM' || error.code === 'EMLINK') {
        await copyFile(src, dst);
        continue;
      }
      throw error;
    }
  }
}

/** Encodes a raw MPEG-4 + AAC clip into dir so /media/ can serve it to the browser encoder. */
async function encodeRawClip(rawName, { filter, tone, seconds = 12, bt601 = false }) {
  const cs = bt601
    ? 'scale=out_color_matrix=bt601:out_range=tv,format=yuv420p,setparams=color_primaries=smpte170m:color_trc=smpte170m:colorspace=smpte170m'
    : 'scale=out_color_matrix=bt709:out_range=tv,format=yuv420p,setparams=color_primaries=bt709:color_trc=bt709:colorspace=bt709';
  const tags = bt601
    ? ['-colorspace', 'smpte170m', '-color_primaries', 'smpte170m', '-color_trc', 'smpte170m', '-color_range', 'tv']
    : ['-colorspace', 'bt709', '-color_primaries', 'bt709', '-color_trc', 'bt709', '-color_range', 'tv'];
  await ffmpeg(
    '-f', 'lavfi', '-i', filter,
    '-f', 'lavfi', '-i', `aevalsrc=0.35*sin(2*PI*t*${tone}):s=48000:d=${seconds}`,
    '-vf', cs, '-c:v', 'mpeg4', '-q:v', '2', '-g', '50', ...tags,
    '-c:a', 'aac', '-b:a', '128k', '-shortest', at(rawName),
  );
}

/** Generates a 12s 25fps H.264 clip via browser VideoEncoder (exact 2s closed GOP = 50 frames). */
async function exportBrowserH264(rawName, dstPath, { bt601 = false } = {}) {
  const b64 = await page.run(async (rawName, canvas) => {
    const media = await engine.open(await bytes(rawName));
    const { file } = await media.export(canvas ? { canvas } : {}, { copy: 'never', videoBitRate: 4e6 });
    await media.close();
    return toBase64(file);
  }, rawName, bt601 ? null : { width: W, height: H, fps: FPS });
  await writeFile(dstPath, Buffer.from(b64, 'base64'));
}

before(async () => {
  dir = await mkdtemp(join(tmpdir(), 'ffmpeg-web-patch-'));
  server = await serve(0, { '/media/': `${dir}/` });
  chrome = await launch({ args: ['--disable-gpu'] });
  page = await chrome.page(`http://localhost:${server.address().port}/test/engine.html`);
  await page.until(() => window.ready);
  await page.run(() => {
    window.bytes = async (name) => (await fetch(`/media/${name}`)).blob();
    window.faulty = (prefer) => {
      const [eng, Real] = [new Engine({ prefer }), Worker];
      window.Worker = class extends Real {
        constructor(url, options) {
          super(String(url).replace('/src/worker.js', '/test/worker.js'), options);
        }
      };
      for (const who of ['screen', 'player', 'exporter']) eng[who].start();
      window.Worker = Real;
      return Object.assign(eng, {
        fail: (who, fault) => eng[who].worker.postMessage(fault),
      });
    };
    window.toBase64 = (blob) => new Promise((resolve) => {
      const r = new FileReader();
      r.onload = () => resolve(r.result.slice(r.result.indexOf(',') + 1));
      r.readAsDataURL(blob);
    });
    window.makeBadge = (color, w = 96, h = 40) => {
      const c = new OffscreenCanvas(w, h);
      const ctx = c.getContext('2d');
      ctx.fillStyle = color;
      ctx.fillRect(0, 0, w, h);
      ctx.fillStyle = '#ffffff';
      ctx.fillRect(8, 8, w - 16, h - 16);
      return c.convertToBlob({ type: 'image/png' });
    };
  });

  await ensureSharedFiles('base', BASE_FILES, async (targetDir) => {
    const out = (name) => join(targetDir, name);
    await Promise.all([
      // Main 12s BT.709 clip A (300 frames @ 25fps, 2s GOP = 50 frames), moving bars + frame counter pattern.
      encodeRawClip('raw-a.mp4', {
        filter: `testsrc2=s=${W}x${H}:r=${FPS}:d=12`,
        tone: 440,
        seconds: 12,
      }),
      // Second 12s BT.709 clip B for joins, dissolves, and PiP.
      encodeRawClip('raw-b.mp4', {
        filter: `smptehdbars=s=${W}x${H}:r=${FPS}:d=12,hue=h=t*25`,
        tone: 660,
        seconds: 12,
      }),
      // Static BT.709 clip for strict seam color/luma <= 1.0 level verification.
      encodeRawClip('raw-static.mp4', {
        filter: `smptehdbars=s=${W}x${H}:r=${FPS}:d=12`,
        tone: 330,
        seconds: 12,
      }),
      // Mismatched-size 160x90 clip for PiP source (different resolution from main clip).
      ffmpeg(
        '-f', 'lavfi', '-i', `testsrc=s=160x90:r=${FPS}:d=6`,
        '-vf', 'scale=out_color_matrix=bt709:out_range=tv,format=yuv420p,setparams=color_primaries=bt709:color_trc=bt709:colorspace=bt709',
        '-c:v', 'mpeg4', '-q:v', '2', '-g', '25', out('pip-small.mp4'),
      ),
      // External BGM audio track for #272 + PR #3 combined test.
      ffmpeg('-f', 'lavfi', '-i', 'aevalsrc=0.25*sin(2*PI*t*880):s=48000:d=12', '-c:a', 'aac', '-b:a', '128k', out('bgm.m4a')),
    ]);
    await exportBrowserH264('raw-a.mp4', out('clip-a.mp4'));
    await exportBrowserH264('raw-b.mp4', out('clip-b.mp4'));
    await exportBrowserH264('raw-static.mp4', out('static-709.mp4'));
    await Promise.all([
      // MKV copy truncated mid-file so open() succeeds with missing.fromUs === null and patchExport() must fail closed.
      ffmpeg('-i', out('clip-a.mp4'), '-c', 'copy', out('clip-a.mkv')),
      // Faststart copy (moov at front) truncated mid-mdat so open() reports missing.fromUs and exports intact prefix cleanly.
      ffmpeg('-i', out('clip-a.mp4'), '-c', 'copy', '-movflags', '+faststart', out('faststart.mp4')),
    ]);
    const [fullBuf, mkvBuf, fsBuf] = await Promise.all([
      readFile(out('clip-a.mp4')),
      readFile(out('clip-a.mkv')),
      readFile(out('faststart.mp4')),
    ]);
    await Promise.all([
      // Truncated copy of clip-a.mp4 (cut in half) for fail-closed test at open().
      writeFile(out('truncated.mp4'), fullBuf.subarray(0, Math.floor(fullBuf.length * 0.55))),
      writeFile(out('truncated.mkv'), mkvBuf.subarray(0, Math.floor(mkvBuf.length * 0.55))),
      writeFile(out('truncated-mdat.mp4'), fsBuf.subarray(0, Math.floor(fsBuf.length * 0.55))),
    ]);
  });
});

after(async () => {
  await chrome?.close();
  server?.close();
  await rm(dir, { recursive: true, force: true });
});

const noMoreThanSaid = ({ bytes, plan: { copy } }, what) => assert.ok(bytes <= copy.bytes, `${what}: ${copy.bytes} bytes planned, ${bytes} made`);

async function runSingle(name, edit = {}, options = {}) {
  const { data, ...done } = await page.run(async (name, edit, options) => {
    const useFault = options.soundPlanBudget !== undefined;
    const eng = useFault ? faulty() : engine;
    if (useFault) eng.fail('exporter', { fault: 'sound-plan-budget', bytes: options.soundPlanBudget });
    const media = await eng.open(await bytes(name));
    const soundMedias = [];
    try {
      const ovs = await Promise.all((options.overlaySpecs ?? []).map(async (s) => ({
        image: await makeBadge(s.color, s.w, s.h),
        x: s.x, y: s.y, width: s.width, height: s.height, fromUs: s.fromUs, untilUs: s.untilUs,
      })));
      const sounds = [];
      for (const s of options.soundSpecs ?? []) {
        const sm = await eng.open(await bytes(s.file));
        soundMedias.push(sm);
        sounds.push({ media: sm, atUs: s.atUs ?? 0, volume: s.volume ?? 0.5 });
      }
      const opts = {
        ...(options.copy ? { copy: options.copy } : {}),
        ...(ovs.length ? { overlays: ovs } : {}),
        ...(sounds.length ? { sounds } : {}),
        ...(options.videoBitRate ? { videoBitRate: options.videoBitRate } : {}),
      };
      const plan = await media.plan(edit, opts);
      const ticks = [];
      const res = await media.export(edit, { ...opts, onProgress: (p) => ticks.push(p) });
      const { file, ...rest } = res;
      return { ...rest, plan, ticks, data: await toBase64(file) };
    } finally {
      for (const sm of soundMedias) await sm.close();
      await media.close();
      if (useFault) await eng.close();
    }
  }, name, edit, options);
  const outName = `patch-out-${++outSeq}.mp4`;
  await writeFile(at(outName), Buffer.from(data, 'base64'));
  return { ...done, outName, path: at(outName) };
}

async function runJoined(names, edit, options = {}) {
  const { data, ...done } = await page.run(async (names, edit, options) => {
    const medias = await Promise.all(names.map(async (n) => engine.open(await bytes(n))));
    const reel = engine.join(Object.fromEntries(medias.map((m, i) => [i + 1, m])));
    try {
      const ovs = await Promise.all((options.overlaySpecs ?? []).map(async (s) => ({
        image: await makeBadge(s.color, s.w, s.h),
        x: s.x, y: s.y, width: s.width, height: s.height, fromUs: s.fromUs, untilUs: s.untilUs,
      })));
      const opts = {
        ...(options.copy ? { copy: options.copy } : {}),
        ...(ovs.length ? { overlays: ovs } : {}),
        ...(options.videoBitRate ? { videoBitRate: options.videoBitRate } : {}),
      };
      const plan = await reel.plan(edit, opts);
      const { file, ...rest } = await reel.export(edit, opts);
      return { ...rest, plan, data: await toBase64(file) };
    } finally {
      await reel.close();
      for (const m of medias) await m.close();
    }
  }, names, edit, options);
  const outName = `patch-out-${++outSeq}.mp4`;
  await writeFile(at(outName), Buffer.from(data, 'base64'));
  return { ...done, outName, path: at(outName) };
}

test('head title + mid-clip image + dissolve: untouched frames are byte-identical, modified frames PSNR >= 40 dB, 3-player seek ok', async () => {
  // 24s joined reel (clip-a 12s + clip-b 12s): 2s head title, 0.4s dissolve at 12s, 2s image at 16s..18s.
  const edit = {
    canvas: { width: W, height: H, fps: FPS },
    parts: [
      { file: 1, startUs: 0, endUs: 12 * S },
      { file: 2, startUs: 0, endUs: 12 * S, enter: { kind: 'dissolve', lengthUs: 0.4 * S } },
    ],
  };
  const overlaySpecs = [
    { color: '#cc2222', x: 0.05, y: 0.05, width: 0.3, height: 0.2, fromUs: 0, untilUs: 2 * S },
    { color: '#22aa44', x: 0.6, y: 0.7, width: 0.3, height: 0.2, fromUs: 16 * S, untilUs: 18 * S },
  ];
  const patched = await runJoined(['clip-a.mp4', 'clip-b.mp4'], edit, { overlaySpecs });
  const full = await runJoined(['clip-a.mp4', 'clip-b.mp4'], edit, { overlaySpecs, copy: 'never', videoBitRate: 8e6 });

  assert.equal(patched.plan.copy.possible, true, JSON.stringify(patched.plan.copy));
  assert.equal(patched.plan.copy.patch, true);
  assert.equal(patched.copied, true);
  assert.equal(patched.patch, true);
  assert.equal(patched.because, null);
  assert.equal(patched.fellBack, null);
  assert.equal(full.copied, false);
  assert.equal(full.because, 'never');
  assert.ok(patched.plan.copy.encodedUs > 0 && patched.plan.copy.encodedUs < 12 * S, `encodedUs=${patched.plan.copy.encodedUs}`);

  const [srcA, srcB, got, ref, meta] = await Promise.all([
    rawFrames(at('clip-a.mp4')),
    rawFrames(at('clip-b.mp4')),
    rawFrames(patched.path),
    rawFrames(full.path),
    frameMeta(patched.path),
  ]);
  assert.equal(got.length, 600, 'exact 24s @ 25fps frame count');
  assert.equal(ref.length, 600);

  // Untouched interior ranges: [4s..10s) of clip-a (frames 100..249) and [20s..24s) of clip-b (frames 500..599) must be byte-identical.
  for (let i = 100; i < 250; i++) {
    assert.equal(sha256(got[i]), sha256(srcA[i]), `untouched clip-a frame ${i} must be byte-identical`);
  }
  for (let i = 500; i < 600; i++) {
    assert.equal(sha256(got[i]), sha256(srcB[i - 300]), `untouched clip-b frame ${i} must be byte-identical`);
  }

  // Modified frames (head title 0..49, dissolve 295..304, mid image 400..449) match full re-encode at PSNR >= 40 dB.
  let minPsnr = Infinity;
  for (const [a, b] of [[0, 50], [295, 305], [400, 450]]) {
    for (let i = a; i < b; i++) {
      const p = psnr(got[i], ref[i]);
      if (p < minPsnr) minPsnr = p;
    }
  }
  assert.ok(minPsnr >= 40, `modified frame min PSNR ${minPsnr.toFixed(2)} dB < 40 dB`);

  // Strictly monotonic timestamps (40ms grid) and uniform VUI colour tags across every frame.
  for (let i = 0; i < meta.length; i++) {
    const pts = Number(meta[i].pts_time);
    assert.ok(Math.abs(pts - i / FPS) <= 0.002, `frame ${i} pts=${pts}`);
    assert.equal(meta[i].color_range, meta[0].color_range, `frame ${i} color_range mismatch`);
    assert.equal(meta[i].color_space, meta[0].color_space, `frame ${i} color_space mismatch`);
    assert.equal(meta[i].color_primaries, meta[0].color_primaries, `frame ${i} color_primaries mismatch`);
    assert.equal(meta[i].color_transfer, meta[0].color_transfer, `frame ${i} color_transfer mismatch`);
  }

  // Playback + 10 seeks around all seams in Chrome <video> and FFmpeg -xerror.
  const seeks = [0.2, 1.9, 2.0, 2.1, 11.8, 12.0, 12.2, 15.9, 18.0, 22.5];
  await ffmpegSeeks(patched.path, seeks);
  const played = await playAndSeekInChrome(patched.outName, seeks);
  assert.equal(played.ok, true);
});

test('seam colour/luma continuity is <= 1.0 level on static BT.709 clip with mid-clip overlay', async () => {
  // Overlay occupies [4s, 6s) in top-left corner; seams lie at frame 100 (4.0s) and frame 150 (6.0s).
  // Put overlay at [4.0s, 5.0s) so frames [5.0s..6.0s) are re-encoded clean tail right next to copied frame 150!
  const overlaySpecs = [{ color: '#dd3333', x: 0.05, y: 0.05, width: 0.25, height: 0.2, fromUs: 4 * S, untilUs: 5 * S }];
  const out = await runSingle('static-709.mp4', {}, { overlaySpecs });
  assert.equal(out.copied, true);
  assert.equal(out.plan.copy.patch, true);
  const [src, got, meta] = await Promise.all([rawFrames(at('static-709.mp4')), rawFrames(out.path), frameMeta(out.path)]);
  assert.equal(got.length, 300);

  // Clean head [0..99] and clean tail [150..299] byte-identical to source.
  for (let i = 0; i < 100; i++) assert.equal(sha256(got[i]), sha256(src[i]), `head frame ${i}`);
  for (let i = 150; i < 300; i++) assert.equal(sha256(got[i]), sha256(src[i]), `tail frame ${i}`);

  // Exit seam: last re-encoded clean frame (149) vs first copied frame (150) must match within <= 1.0 level.
  const d = seamDiff(got[149], got[150]);
  assert.ok(d.y <= 1.0 && d.u <= 1.0 && d.v <= 1.0, `exit seam diff too high: Y=${d.y.toFixed(3)} U=${d.u.toFixed(3)} V=${d.v.toFixed(3)}`);
  assert.equal(meta[149].color_space, meta[150].color_space);
  assert.equal(meta[149].color_range, meta[150].color_range);
});

test('PiP (#294) + added music (#272) + per-part colour/speed keep untouched spans byte-identical', async () => {
  // 1. PiP with mismatched-resolution source (pip-small.mp4 160x90 on 320x180 clip-a) at [4s..6s).
  const pipEdit = {
    canvas: { width: W, height: H, fps: FPS },
    parts: [{ file: 1, startUs: 0, endUs: 12 * S }],
    over: [{ file: 2, startUs: 0, endUs: 2 * S, atUs: 4 * S, box: { x: 0.65, y: 0.6, width: 0.3, height: 0.3 } }],
  };
  const pipOut = await runJoined(['clip-a.mp4', 'pip-small.mp4'], pipEdit);
  assert.deepEqual([pipOut.plan.copy.possible, pipOut.plan.copy.patch, pipOut.copied, pipOut.fellBack], [true, true, true, null]);
  const [srcA, pipFrames] = await Promise.all([rawFrames(at('clip-a.mp4')), rawFrames(pipOut.path)]);
  assert.equal(pipFrames.length, 300);
  for (let i = 0; i < 100; i++) assert.equal(sha256(pipFrames[i]), sha256(srcA[i]), `PiP clean head frame ${i}`);
  for (let i = 150; i < 300; i++) assert.equal(sha256(pipFrames[i]), sha256(srcA[i]), `PiP clean tail frame ${i}`);

  // 2. Added BGM (#272) + head title overlay: video partial-copies, audio re-encodes via AudioEncoder/FFmpeg.
  const musicOut = await runSingle('clip-a.mp4', {}, {
    overlaySpecs: [{ color: '#2244cc', x: 0.1, y: 0.1, width: 0.3, height: 0.2, fromUs: 0, untilUs: 2 * S }],
    soundSpecs: [{ file: 'bgm.m4a', atUs: 0, volume: 0.5 }],
  });
  assert.deepEqual([musicOut.plan.copy.possible, musicOut.plan.copy.patch, musicOut.plan.copy.sound, musicOut.copied], [true, true, 'encode', true]);
  const musicFrames = await rawFrames(musicOut.path);
  assert.equal(musicFrames.length, 300);
  for (let i = 50; i < 300; i++) assert.equal(sha256(musicFrames[i]), sha256(srcA[i]), `music+overlay clean frame ${i}`);

  // 3. Per-part colour + speed: part 0 (4s @ 2x = 2s, mono) re-encodes, part 1 (8s @ 1x) copies verbatim.
  const partEdit = {
    parts: [
      { startUs: 0, endUs: 4 * S, speed: 2, look: 'mono' },
      { startUs: 4 * S, endUs: 12 * S },
    ],
  };
  const partOut = await runSingle('clip-a.mp4', partEdit);
  assert.deepEqual([partOut.plan.copy.possible, partOut.plan.copy.patch, partOut.copied, partOut.fellBack], [true, true, true, null]);
  const partFrames = await rawFrames(partOut.path);
  assert.equal(partFrames.length, 250, '2s + 8s = 10s @ 25fps');
  for (let i = 50; i < 250; i++) assert.equal(sha256(partFrames[i]), sha256(srcA[i + 50]), `per-part untouched frame ${i}`);
});

test('re-open exported patch MP4 and re-cut across seams loses zero frames', async () => {
  const first = await runSingle('clip-a.mp4', {}, {
    overlaySpecs: [{ color: '#ee8800', x: 0.1, y: 0.1, width: 0.25, height: 0.2, fromUs: 0, untilUs: 2 * S }],
  });
  assert.equal(first.copied, true);
  // Re-open the patched MP4 and trim across the seam (1.0s .. 9.0s = 8.0s = 200 frames).
  const second = await runSingle(first.outName, { parts: [{ startUs: 1 * S, endUs: 9 * S }] });
  assert.equal(second.copied, true);
  assert.equal(second.fellBack, null);
  const [firstFrames, secondFrames] = await Promise.all([rawFrames(first.path), rawFrames(second.path)]);
  assert.equal(secondFrames.length, 200, 're-cut must keep exact 200 frames');
  for (let i = 25; i < 200; i++) {
    assert.equal(sha256(secondFrames[i]), sha256(firstFrames[i + 25]), `re-cut copied frame ${i} mismatch`);
  }
  await ffmpegSeeks(second.path, [0.1, 0.9, 1.0, 1.1, 4.0, 7.5]);
});

test('cancel mid-patch export leaves no stale state and truncated input fails closed', async () => {
  const res = await page.run(async () => {
    const media = await engine.open(await bytes('clip-a.mp4'));
    const ov = [
      { image: await makeBadge('#9922cc'), x: 0.1, y: 0.1, width: 0.3, height: 0.2, fromUs: 0, untilUs: 2e6 },
      { image: await makeBadge('#2299cc'), x: 0.5, y: 0.5, width: 0.3, height: 0.2, fromUs: 6e6, untilUs: 8e6 },
    ];
    try {
      const ac = new AbortController();
      let aborted = false;
      const timer = setTimeout(() => ac.abort(), 15);
      try {
        await media.export({}, {
          overlays: ov,
          signal: ac.signal,
          onProgress: (p) => { if (p > 0) ac.abort(); },
        });
      } catch (e) {
        aborted = e?.name === 'AbortError' || e?.reason === 'cancelled';
      } finally {
        clearTimeout(timer);
      }
      // Next export on the same media must succeed cleanly.
      const next = await media.export({}, { overlays: ov });
      return { aborted, nextCopied: next.copied, nextPatch: next.patch, nextBytes: next.bytes, nextFellBack: next.fellBack };
    } finally {
      await media.close();
    }
  });
  assert.equal(res.aborted, true, 'cancelled patch export must reject with AbortError');
  assert.deepEqual([res.nextCopied, res.nextPatch, res.nextFellBack], [true, true, null]);
  assert.ok(res.nextBytes > 50_000);

  // Truncated inputs without a known prefix end must fail closed (moov-at-end at open() and truncated MKV during patchExport()).
  for (const badFile of ['truncated.mp4', 'truncated.mkv']) {
    const trunc = await page.run(async (badFile) => {
      let media = null;
      try {
        media = await engine.open(await bytes(badFile));
        const ov = [{ image: await makeBadge('#cc2222'), x: 0.1, y: 0.1, width: 0.3, height: 0.2, fromUs: 0, untilUs: 2e6 }];
        await media.export({}, { overlays: ov });
        return { ok: true };
      } catch (e) {
        return { ok: false, name: e?.name, reason: e?.reason, message: e?.message };
      } finally {
        await media?.close();
      }
    }, badFile);
    assert.equal(trunc.ok, false, `${badFile} must fail closed, got ${JSON.stringify(trunc)}`);
    assert.equal(trunc.reason, 'incomplete', `${badFile} expected incomplete, got ${JSON.stringify(trunc)}`);
  }

  // Faststart MP4 truncated mid-mdat exposes missing.fromUs and exports only the intact prefix via patch without error.
  const fsTrunc = await page.run(async () => {
    const media = await engine.open(await bytes('truncated-mdat.mp4'));
    try {
      const ov = [{ image: await makeBadge('#cc2222'), x: 0.1, y: 0.1, width: 0.3, height: 0.2, fromUs: 0, untilUs: 2e6 }];
      const out = await media.export({}, { overlays: ov });
      return {
        missing: media.missing,
        durationUs: media.durationUs,
        copied: out.copied,
        patch: out.patch,
        fellBack: out.fellBack,
        data: await toBase64(out.file),
      };
    } finally {
      await media.close();
    }
  });
  assert.ok(fsTrunc.missing && fsTrunc.missing.fromUs === fsTrunc.durationUs && fsTrunc.durationUs < 12 * S);
  assert.deepEqual([fsTrunc.copied, fsTrunc.patch, fsTrunc.fellBack], [true, true, null]);
  const fsOut = at('truncated-mdat-out.mp4');
  await writeFile(fsOut, Buffer.from(fsTrunc.data, 'base64'));
  const { stderr: fsErr } = await ffmpeg('-xerror', '-i', fsOut, '-f', 'null', '-');
  assert.equal(fsErr.toString(), '', `truncated-mdat output had ffmpeg errors: ${fsErr.toString()}`);
});

test('MP4 A/V file-order interleaving stays <= 2 s across long mid & trailing dirty spans (COPY.PARTS and COPY.PICTURES)', async () => {
  // Build a clean 60s 25fps H.264+AAC clip (exact 1500 video frames, zero loop-seam drift) so removing advanceAudio produces ~20s skew.
  await ffmpeg(
    '-stream_loop', '4', '-i', at('clip-a.mp4'),
    '-f', 'lavfi', '-i', 'aevalsrc=0.2*sin(2*PI*440*t):s=48000:c=stereo:d=60',
    '-map', '0:v:0', '-map', '1:a:0', '-c:v', 'copy', '-c:a', 'aac', '-b:a', '96k', '-t', '60', '-movflags', '+faststart',
    at('long-60s.mp4'),
  );
  // 1. Mid-clip 30s dirty span [10s..40s) on 60s clip (COPY.PARTS lossless audio).
  const midOv = [{ color: '#cc3322', x: 0.1, y: 0.1, width: 0.3, height: 0.2, fromUs: 10 * S, untilUs: 40 * S }];
  const midPatch = await runSingle('long-60s.mp4', {}, { overlaySpecs: midOv });
  assert.deepEqual([midPatch.copied, midPatch.patch, midPatch.sound, midPatch.fellBack], [true, true, 'copy', null]);
  const midPatchSkew = await maxAvInterleaveSkewSec(midPatch.path);
  assert.ok(midPatchSkew <= 2.0, `mid 30s dirty span COPY.PARTS A/V skew ${midPatchSkew.toFixed(3)}s > 2.0s`);

  // 2. Trailing 6s dirty span [6s..12s) at the end of 12s clip (COPY.PARTS lossless audio).
  const tailOv = [{ color: '#22aa66', x: 0.5, y: 0.5, width: 0.3, height: 0.2, fromUs: 6 * S, untilUs: 12 * S }];
  const tailPatch = await runSingle('clip-a.mp4', {}, { overlaySpecs: tailOv });
  assert.deepEqual([tailPatch.copied, tailPatch.patch, tailPatch.sound, tailPatch.fellBack], [true, true, 'copy', null]);
  const [srcA, tailFrames, tailSkew] = await Promise.all([
    rawFrames(at('clip-a.mp4')),
    rawFrames(tailPatch.path),
    maxAvInterleaveSkewSec(tailPatch.path),
  ]);
  assert.equal(tailFrames.length, 300);
  for (let i = 0; i < 150; i++) assert.equal(sha256(tailFrames[i]), sha256(srcA[i]), `tail-patch clean frame ${i}`);
  assert.ok(tailSkew <= 2.0, `trailing dirty span COPY.PARTS A/V skew ${tailSkew.toFixed(3)}s > 2.0s`);

  // 3. Mid-clip 30s dirty span [10s..40s) with added BGM (COPY.PICTURES re-encoded audio).
  const musicPatch = await runSingle('long-60s.mp4', {}, {
    overlaySpecs: midOv,
    soundSpecs: [{ file: 'bgm.m4a', atUs: 0, volume: 0.5 }],
  });
  assert.deepEqual([musicPatch.copied, musicPatch.patch, musicPatch.sound, musicPatch.fellBack], [true, true, 'encode', null]);
  const musicSkew = await maxAvInterleaveSkewSec(musicPatch.path);
  assert.ok(musicSkew <= 2.0, `mid 30s dirty span COPY.PICTURES A/V skew ${musicSkew.toFixed(3)}s > 2.0s`);
});

/**
 * What clip-a.mp4 becomes by `edit`, with a badge by `overlaySpec` on it, in an engine in which `fault` happens; `swapped`: how many
 * pictures the encoder gave ahead of others.
 */
async function runFault(fault, overlaySpec, edit = {}, options = {}) {
  const { data, ...rest } = await page.run(async (fault, s, edit, options) => {
    const eng = faulty();
    const media = await eng.open(await bytes('clip-a.mp4'));
    try {
      const overlays = s && [{
        image: await makeBadge(s.color, 96, 40),
        x: s.x, y: s.y, width: s.width, height: s.height, fromUs: s.fromUs, untilUs: s.untilUs,
      }];
      eng.fail('exporter', fault);
      const { file, ...info } = await media.export(edit, { ...options, ...(overlays && { overlays }) });
      const counts = new Promise((resolve) => eng.exporter.worker.addEventListener('message', ({ data }) => data.fault === 'counts' && resolve(data)));
      eng.fail('exporter', { fault: 'counts' });
      return { ...info, data: await toBase64(file), swapped: (await counts).swapped };
    } finally {
      await media.close();
      await eng.close();
    }
  }, fault, overlaySpec, edit, options);
  const outName = `patch-fault-${++outSeq}.mp4`;
  await writeFile(at(outName), Buffer.from(data, 'base64'));
  return { ...rest, path: at(outName) };
}

test('8-bit unrecognized color matrix (BT.2020 matrix=9) refuses patch and preserves base refusal', async () => {
  await ffmpeg(
    '-f', 'lavfi', '-i', `testsrc2=s=${W}x${H}:r=${FPS}:d=12`,
    '-f', 'lavfi', '-i', 'aevalsrc=0.3*sin(2*PI*t*440):s=48000:d=12',
    '-vf', 'format=yuv420p,setparams=color_primaries=bt2020:color_trc=bt709:colorspace=bt2020nc',
    '-c:v', 'libx264', '-preset', 'ultrafast', '-crf', '23', '-g', '50', '-keyint_min', '50', '-sc_threshold', '0',
    '-colorspace', 'bt2020nc', '-color_primaries', 'bt2020', '-color_trc', 'bt709', '-color_range', 'tv',
    '-c:a', 'aac', '-b:a', '128k', '-shortest', at('bt2020-8bit.mp4'),
  );
  const res = await page.run(async () => {
    const media = await engine.open(await bytes('bt2020-8bit.mp4'));
    try {
      const ov = [{ image: await makeBadge('#cc2222'), x: 0.1, y: 0.1, width: 0.3, height: 0.2, fromUs: 0, untilUs: 2e6 }];
      const plan = await media.plan({}, { overlays: ov });
      return { planCopy: plan.copy };
    } finally {
      await media.close();
    }
  });
  assert.equal(res.planCopy.possible, false, `BT.2020 8-bit must refuse patch, got ${JSON.stringify(res)}`);
  assert.equal(res.planCopy.because, 'overlays', `BT.2020 8-bit refusal reason, got ${JSON.stringify(res)}`);
});

test('sub-frame overlay bounds align to frame grid without duplicating boundary frames', async () => {
  // 25fps (40ms grid): [8.49s, 10.49s) affects frames 213 (8.52s) .. 262 (10.48s), NOT frame 212 (8.48s) or 263 (10.52s).
  const overlaySpecs = [{ color: '#cc44aa', x: 0.1, y: 0.1, width: 0.3, height: 0.2, fromUs: 8_490_000, untilUs: 10_490_000 }];
  const patched = await runSingle('clip-a.mp4', {}, { overlaySpecs });
  // Pass canvas so full re-encode stays in BT.709 (matching clip-a.mp4 and patched) instead of SD BT.601.
  const full = await runSingle('clip-a.mp4', { canvas: { width: W, height: H, fps: FPS } }, { overlaySpecs, copy: 'never', videoBitRate: 8e6 });
  assert.deepEqual([patched.plan.copy.possible, patched.plan.copy.patch, patched.copied, patched.fellBack], [true, true, true, null]);
  const [srcA, got, ref, meta] = await Promise.all([
    rawFrames(at('clip-a.mp4')),
    rawFrames(patched.path),
    rawFrames(full.path),
    frameMeta(patched.path),
  ]);
  assert.equal(got.length, 300, 'exact 300 frames without boundary duplication');
  assert.equal(sha256(got[212]), sha256(srcA[212]), 'frame 212 (8.48s) must be untouched and not duplicated');
  assert.notEqual(sha256(got[212]), sha256(got[213]), 'frame 213 (8.52s) must not duplicate frame 212');
  for (let i = 0; i < 213; i++) {
    assert.equal(sha256(got[i]), sha256(srcA[i]), `clean frame ${i} before 8.52s must be byte-identical`);
  }
  assert.ok(psnr(got[213], srcA[213]) < 30, 'frame 213 (8.52s) must carry the overlay');
  assert.ok(psnr(got[262], srcA[262]) < 30, 'frame 262 (10.48s) must carry the overlay');
  assert.ok(psnr(got[263], srcA[263]) >= 40, 'frame 263 (10.52s) must not carry the overlay');
  let minPsnr = Infinity;
  for (let i = 213; i < 263; i++) {
    const p = psnr(got[i], ref[i]);
    if (p < minPsnr) minPsnr = p;
  }
  assert.ok(minPsnr >= 40, `sub-frame overlay modified frames min PSNR ${minPsnr.toFixed(2)} dB < 40 dB`);
  for (let i = 0; i < meta.length; i++) {
    assert.ok(Math.abs(Number(meta[i].pts_time) - i / FPS) <= 0.002, `frame ${i} pts=${meta[i].pts_time}`);
    assert.equal(meta[i].color_space, meta[0].color_space, `frame ${i} color_space mismatch`);
  }
});

test('dirty-span browser decode error, encoder reorder, and late keyframe full-range fall back cleanly to full re-encode', async () => {
  const ov2s = { color: '#cc2222', x: 0.1, y: 0.1, width: 0.3, height: 0.2, fromUs: 2 * S, untilUs: 4 * S };
  const ov6s = { color: '#2288cc', x: 0.1, y: 0.1, width: 0.3, height: 0.2, fromUs: 2 * S, untilUs: 8 * S };

  // 1. P0: Browser VideoDecoder error during dirty span falls back to full re-encode (with FFmpeg decode).
  const decErr = await runFault({ fault: 'dies', after: 5 }, ov2s);
  assert.equal(decErr.copied, false, `decode error should fall back, got ${JSON.stringify(decErr)}`);
  assert.ok(decErr.fellBack, `decode error must populate fellBack: ${JSON.stringify(decErr)}`);
  assert.equal((await rawFrames(decErr.path)).length, 300);

  // 2. P1: Encoder reordering chunks during dirty span is caught by chunk.timestamp check and falls back.
  const reord = await runFault({ fault: 'reorder', always: true }, ov2s);
  assert.equal(reord.copied, false, `reorder fault should fall back, got ${JSON.stringify(reord)}`);
  assert.ok(reord.fellBack, `reorder fault must populate fellBack: ${JSON.stringify(reord)}`);
  assert.equal((await rawFrames(reord.path)).length, 300);

  // A consistently wrong flag with unchanged studio-range pixels can be corrected without encoding the other spans.
  const kept = await runFault({ fault: 'range', fullRange: true, always: true }, ov2s);
  assert.deepEqual([kept.copied, kept.patch, kept.fellBack], [true, true, null]);
  const tagged = await frameMeta(kept.path);
  assert.equal(tagged.length, 300);
  assert.ok(tagged.every((frame) => frame.color_range === 'tv'));

  // 3. P2: Encoder switching to full-range (pc) on keyframe #5 (2nd keyframe of 6s dirty span, after the one that tells the order, 2 probe
  // keyframes and the 1st dirty keyframe).
  const lateRange = await runFault({ fault: 'range', fullRange: true, at: 5 }, ov6s);
  assert.equal(lateRange.copied, false, `late full-range keyframe should fall back, got ${JSON.stringify(lateRange)}`);
  assert.ok(lateRange.fellBack, `late full-range keyframe must populate fellBack: ${JSON.stringify(lateRange)}`);
  const [rangeFrames, rangeMeta] = await Promise.all([rawFrames(lateRange.path), frameMeta(lateRange.path)]);
  assert.equal(rangeFrames.length, 300);
  for (let i = 0; i < rangeMeta.length; i++) {
    assert.equal(rangeMeta[i].color_range, 'tv', `fallback frame ${i} must stay tv range`);
  }
});

test('an encoder that says it puts pictures ahead of others is not begun with, and where there is no other FFmpeg takes over', async () => {
  const title = { color: '#cc2222', x: 0.1, y: 0.1, width: 0.3, height: 0.2, fromUs: 2 * S, untilUs: 4 * S };
  const cases = { title: [300, title], cut: [150, null, { parts: [{ startUs: S, endUs: 7 * S }] }], whole: [300, null, {}, { copy: 'never' }] };
  for (const [what, [count, ...how]] of Object.entries(cases)) {
    const made = await runFault({ fault: 'reorder', says: true, width: W }, ...how);
    assert.deepEqual([made.swapped, made.fellBack, made.copied, made.encodedBy], what === 'whole' ? [0, null, false, 'browser'] : [0, null, true, null], what);
    assert.equal((await rawFrames(made.path)).length, count, what);
    const alone = await runFault({ fault: 'reorder', says: true, width: W, alone: true }, ...how);
    assert.deepEqual([alone.swapped > 0, typeof alone.fellBack, alone.copied, alone.encodedBy], [true, 'string', false, 'ffmpeg'], `${what}, without Baseline`);
    assert.equal((await rawFrames(alone.path)).length, count, `${what}, without Baseline`);
  }
});

test('the pictures of a fade are those of an export of the whole, from its first to its last', async () => {
  // Of the whole film and of its parts. The last picture of one is a key picture, which could be copied; the last part begins between two pictures.
  const edit = {
    canvas: { width: W, height: H, fps: FPS }, // for both to be in BT.709: a small film that is encoded as a whole is not
    fadeInUs: 0.4 * S, fadeOutUs: 0.4 * S,
    parts: [{ startUs: 0, endUs: 1.64 * S }, { startUs: 1.64 * S, endUs: 7.01 * S, fadeInUs: 0.4 * S, fadeOutUs: 0.4 * S }, { startUs: 7.01 * S, endUs: 12 * S, fadeInUs: 0.4 * S }],
  };
  const patched = await runSingle('clip-a.mp4', edit);
  const full = await runSingle('clip-a.mp4', edit, { copy: 'never', videoBitRate: 8e6 });
  assert.deepEqual([patched.copied, patched.patch, patched.fellBack, full.copied], [true, true, null, false]);
  const [got, ref] = await Promise.all([rawFrames(patched.path), rawFrames(full.path)]);
  assert.deepEqual([got.length, ref.length], [300, 300]);
  got.forEach((picture, i) => assert.ok(psnr(picture, ref[i]) >= 38, `picture ${i}: ${psnr(picture, ref[i]).toFixed(1)} dB`));
});

test('joined dirty-span export stays O(1) in WASM memory and interleaves A/V regardless of dirty-span length', async () => {
  // Build a 120s 320x180 25fps H.264+AAC clip in <50ms by stream-copy looping clip-a.mp4 (12s x 10).
  await ffmpeg('-stream_loop', '9', '-i', at('clip-a.mp4'), '-c', 'copy', '-movflags', '+faststart', at('long-120s.mp4'));
  const runJoinedDirty = async (dirtySec) => {
    const { data, ...done } = await page.run(async (dirtySec) => {
      const eng = new Engine();
      const media = await eng.open(await bytes('long-120s.mp4'));
      const pip = await eng.open(await bytes('pip-small.mp4'));
      const reel = eng.join({ 1: media, 2: pip });
      try {
        const ovs = [{
          image: await makeBadge('#2266cc', 96, 40),
          x: 0.05, y: 0.05, width: 0.25, height: 0.18,
          fromUs: 20 * 1_000_000, untilUs: (20 + dirtySec) * 1_000_000,
        }];
        const edit = {
          canvas: { width: 320, height: 180, fps: 25 },
          parts: [{ file: 1, startUs: 0, endUs: 120 * 1_000_000 }],
          over: [{ file: 2, startUs: 0, endUs: 2 * 1_000_000, atUs: 20 * 1_000_000, box: { x: 0.65, y: 0.6, width: 0.3, height: 0.3 } }],
        };
        const { file, ...rest } = await reel.export(edit, { copy: 'auto', overlays: ovs });
        return { ...rest, data: await toBase64(file) };
      } finally {
        await reel.close();
        await pip.close();
        await media.close();
        await eng.close();
      }
    }, dirtySec);
    const outName = `patch-mem-${dirtySec}s-${++outSeq}.mp4`;
    await writeFile(at(outName), Buffer.from(data, 'base64'));
    return { ...done, path: at(outName) };
  };

  // Comparing a 4s dirty span vs a 60s dirty span (15x longer) catches any per-second WASM heap accumulation
  // (such as un-drained joined audio filters or buffered dirty packets).
  const shortRes = await runJoinedDirty(4);
  const longRes = await runJoinedDirty(60);
  assert.deepEqual([shortRes.copied, shortRes.patch, shortRes.fellBack], [true, true, null]);
  assert.deepEqual([longRes.copied, longRes.patch, longRes.fellBack], [true, true, null]);
  const deltaMB = (longRes.memoryBytes - shortRes.memoryBytes) / (1024 * 1024);
  assert.ok(
    deltaMB <= 16,
    `60s joined dirty span grew WASM memory by ${deltaMB.toFixed(1)} MB over 4s span (short=${(shortRes.memoryBytes / 1048576).toFixed(1)} MB, long=${(longRes.memoryBytes / 1048576).toFixed(1)} MB)`,
  );

  // Verify A/V packet interleaving stays bounded across the 60s dirty span.
  const { stdout } = await run('ffprobe', [
    '-v', 'error', '-show_packets', '-show_entries', 'packet=codec_type,pts_time,pos', '-of', 'json', longRes.path,
  ], { maxBuffer: 1 << 28 });
  const pkts = JSON.parse(stdout).packets.sort((a, b) => Number(a.pos) - Number(b.pos));
  let lastV = null;
  let lastA = null;
  let maxSkew = 0;
  for (const p of pkts) {
    const t = Number(p.pts_time);
    if (!Number.isFinite(t)) continue;
    if (p.codec_type === 'video') lastV = t;
    else if (p.codec_type === 'audio') lastA = t;
    if (lastV !== null && lastA !== null) maxSkew = Math.max(maxSkew, Math.abs(lastV - lastA));
  }
  assert.ok(maxSkew <= 2.5, `60s joined dirty span max A/V skew ${maxSkew.toFixed(3)}s > 2.5s`);
});

test('multi-part no-delete cuts: trailing edit preserves all middle frames, tail fade patches without fallback, off-grid fade ends dark, and cut-spanning overlay stays A/V interleaved', async () => {
  // 1. 3 parts with no deletion (0-4s, 4-8s, 8-12s), only the last part modified: must preserve all 300 frames.
  const split3Mono = await runSingle('clip-a.mp4', {
    parts: [
      { startUs: 0, endUs: 4 * S },
      { startUs: 4 * S, endUs: 8 * S },
      { startUs: 8 * S, endUs: 12 * S, look: 'mono' },
    ],
  }, { copy: 'auto' });
  assert.deepEqual([split3Mono.copied, split3Mono.patch, split3Mono.fellBack], [true, true, null]);
  const [split3Frames, split3Meta] = await Promise.all([rawFrames(split3Mono.path), frameMeta(split3Mono.path)]);
  assert.equal(split3Frames.length, 300, `3-part trailing mono dropped frames: got ${split3Frames.length}, expected 300`);
  for (let i = 0; i < split3Meta.length; i++) {
    assert.ok(Math.abs(Number(split3Meta[i].pts_time) - i / FPS) <= 0.002, `split3 frame ${i} pts=${split3Meta[i].pts_time}`);
  }

  // Same 3-part no-delete cut with an overlay on only the last part (8-12s).
  const split3Ov = await runSingle('clip-a.mp4', {
    parts: [
      { startUs: 0, endUs: 4 * S },
      { startUs: 4 * S, endUs: 8 * S },
      { startUs: 8 * S, endUs: 12 * S },
    ],
  }, { copy: 'auto', overlaySpecs: [{ color: '#dd4422', x: 0.1, y: 0.1, width: 0.3, height: 0.2, fromUs: 8 * S, untilUs: 12 * S }] });
  assert.deepEqual([split3Ov.copied, split3Ov.patch, split3Ov.fellBack], [true, true, null]);
  assert.equal((await rawFrames(split3Ov.path)).length, 300);

  // 2. Single no-delete cut (0-5s, 5-12s) + tail fadeOutUs (0.5s): must use patch without falling back.
  const splitFade = await runSingle('clip-a.mp4', {
    parts: [
      { startUs: 0, endUs: 5 * S },
      { startUs: 5 * S, endUs: 12 * S },
    ],
    fadeOutUs: 500_000,
  }, { copy: 'auto' });
  assert.deepEqual([splitFade.copied, splitFade.patch, splitFade.fellBack], [true, true, null]);
  assert.equal((await rawFrames(splitFade.path)).length, 300);

  // 3. Off-grid end (8.010s at 25fps) with tail fadeOutUs: last frame must stay faded to dark, matching full re-encode.
  const offGridEdit = { parts: [{ startUs: 0, endUs: 8_010_000 }], fadeOutUs: 1_000_000 };
  const offGridPatch = await runSingle('clip-a.mp4', offGridEdit, { copy: 'auto' });
  const offGridFull = await runSingle('clip-a.mp4', offGridEdit, { copy: 'never' });
  assert.deepEqual([offGridPatch.copied, offGridPatch.patch, offGridPatch.fellBack], [true, true, null]);
  const [ogPatchFrames, ogFullFrames] = await Promise.all([rawFrames(offGridPatch.path), rawFrames(offGridFull.path)]);
  assert.equal(ogPatchFrames.length, ogFullFrames.length);
  const meanLuma = (frame) => {
    let sum = 0;
    for (let i = 0; i < W * H; i++) sum += frame[i];
    return sum / (W * H);
  };
  const lastPatchY = meanLuma(ogPatchFrames.at(-1));
  const lastFullY = meanLuma(ogFullFrames.at(-1));
  assert.ok(
    Math.abs(lastPatchY - lastFullY) <= 10 && lastPatchY < 45,
    `off-grid fade-out last frame luma=${lastPatchY.toFixed(1)} vs full=${lastFullY.toFixed(1)} (must stay dark)`,
  );

  // 4. Overlay spanning an interior no-delete cut (5s cut, overlay 4-64s on 120s clip): A/V skew must stay <= 2s.
  await ffmpeg(
    '-stream_loop', '9', '-i', at('clip-a.mp4'),
    '-f', 'lavfi', '-i', 'aevalsrc=0.2*sin(2*PI*440*t):s=48000:c=stereo:d=120',
    '-map', '0:v:0', '-map', '1:a:0', '-c:v', 'copy', '-c:a', 'aac', '-b:a', '96k', '-t', '120', '-movflags', '+faststart',
    at('long-120s-cut.mp4'),
  );
  const cutSpan = await runSingle('long-120s-cut.mp4', {
    parts: [
      { startUs: 0, endUs: 5 * S },
      { startUs: 5 * S, endUs: 120 * S },
    ],
  }, { copy: 'auto', overlaySpecs: [{ color: '#22aa66', x: 0.1, y: 0.1, width: 0.25, height: 0.18, fromUs: 4 * S, untilUs: 64 * S }] });
  assert.deepEqual([cutSpan.copied, cutSpan.patch, cutSpan.fellBack], [true, true, null]);
  const { stdout } = await run('ffprobe', [
    '-v', 'error', '-show_packets', '-show_entries', 'packet=codec_type,pts_time,pos', '-of', 'json', cutSpan.path,
  ], { maxBuffer: 1 << 28 });
  const pkts = JSON.parse(stdout).packets.sort((a, b) => Number(a.pos) - Number(b.pos));
  let vCount = 0;
  let lastV = null;
  let lastA = null;
  let maxSkew = 0;
  for (const p of pkts) {
    if (p.codec_type === 'video') vCount++;
    const t = Number(p.pts_time);
    if (!Number.isFinite(t)) continue;
    if (p.codec_type === 'video') lastV = t;
    else if (p.codec_type === 'audio') lastA = t;
    if (lastV !== null && lastA !== null) maxSkew = Math.max(maxSkew, Math.abs(lastV - lastA));
  }
  assert.equal(vCount, 3000, `120s cut-spanning overlay frame count=${vCount}, expected 3000`);
  assert.ok(maxSkew <= 2.0, `cut-spanning overlay max A/V skew ${maxSkew.toFixed(3)}s > 2.0s`);
});

test('0-B-frame stream without VUI bitstream_restriction (VideoToolbox-like) keeps all patched frames when decoded by FFmpeg', async () => {
  // Reproduces Apple VideoToolbox H.264 output: High/Main profile, no B-frames (video_delay=0),
  // setsar=0 (no SAR change so FFmpeg keeps one decoder across SPS transitions), bt709 tags,
  // and VUI bitstream_restriction_flag cleared. Inflating bridge SPS max_num_reorder_frames to 2
  // makes FFmpeg drop all but the last frame of any patched segment without error.
  const clearSpsBr = (nalu) => {
    const rbsp = [];
    for (let i = 1, zeros = 0; i < nalu.length; i++) {
      const b = nalu[i];
      if (zeros === 2 && b === 3) { zeros = 0; continue; }
      rbsp.push(b);
      zeros = b === 0 ? zeros + 1 : 0;
    }
    let bit = 0;
    const totalBits = rbsp.length * 8;
    const u = (n) => {
      let v = 0;
      for (let k = 0; k < n; k++, bit++) v = (v << 1) | ((rbsp[bit >> 3] >> (7 - (bit & 7))) & 1);
      return v;
    };
    const ue = () => {
      let lz = 0;
      while (bit < totalBits && u(1) === 0) lz++;
      return lz === 0 ? 0 : ((1 << lz) - 1) + u(lz);
    };
    const se = () => { const k = ue(); return k & 1 ? (k + 1) >> 1 : -(k >> 1); };
    const skipHrd = () => {
      const cnt = ue() + 1;
      u(8);
      for (let i = 0; i < cnt; i++) { ue(); ue(); u(1); }
      u(20);
    };
    const HIGH = new Set([100, 110, 122, 244, 44, 83, 86, 118, 128, 138, 139, 134, 135]);
    const profile = u(8);
    u(16);
    ue();
    if (HIGH.has(profile)) {
      const cf = ue();
      if (cf === 3) u(1);
      ue(); ue(); u(1);
      if (u(1)) {
        const count = cf !== 3 ? 8 : 12;
        for (let i = 0; i < count; i++) {
          if (!u(1)) continue;
          const sz = i < 6 ? 16 : 64;
          for (let j = 0, last = 8, next = 8; j < sz; j++) {
            if (next !== 0) next = (last + se() + 256) & 255;
            last = next === 0 ? last : next;
          }
        }
      }
    }
    ue();
    const poc = ue();
    if (poc === 0) ue();
    else if (poc === 1) { u(1); se(); se(); const n = ue(); for (let i = 0; i < n; i++) se(); }
    ue(); u(1); ue(); ue();
    if (!u(1)) u(1);
    u(1);
    if (u(1)) { ue(); ue(); ue(); ue(); }
    if (!u(1)) return nalu;
    if (u(1) && u(8) === 255) u(32);
    if (u(1)) u(1);
    if (u(1)) { u(4); if (u(1)) u(24); }
    if (u(1)) { ue(); ue(); }
    if (u(1)) { u(32); u(32); u(1); }
    const nalHrd = u(1); if (nalHrd) skipHrd();
    const vclHrd = u(1); if (vclHrd) skipHrd();
    if (nalHrd || vclHrd) u(1);
    u(1);
    const brBit = bit;
    if (!u(1)) return nalu;
    const outBits = [];
    for (let i = 0; i < brBit; i++) outBits.push((rbsp[i >> 3] >> (7 - (i & 7))) & 1);
    outBits.push(0, 1);
    while (outBits.length % 8 !== 0) outBits.push(0);
    const newRbsp = [];
    for (let i = 0; i < outBits.length; i += 8) {
      let byte = 0;
      for (let k = 0; k < 8; k++) byte = (byte << 1) | outBits[i + k];
      newRbsp.push(byte);
    }
    const ebsp = [nalu[0]];
    for (let i = 0, zeros = 0; i < newRbsp.length; i++) {
      const b = newRbsp[i];
      if (zeros === 2 && b <= 3) { ebsp.push(3); zeros = 0; }
      ebsp.push(b);
      zeros = b === 0 ? zeros + 1 : 0;
    }
    return Buffer.from(ebsp);
  };
  const stripBr = async (srcMp4, dstMp4) => {
    const moovEnd = `${dstMp4}.moovend.mp4`;
    const patched = `${dstMp4}.patched.mp4`;
    await ffmpeg('-i', srcMp4, '-c', 'copy', moovEnd);
    const buf = Buffer.from(await readFile(moovEnd));
    const findAvcC = (start, end) => {
      let off = start;
      while (off + 8 <= end) {
        let size = buf.readUInt32BE(off);
        if (size === 0) size = end - off;
        if (size < 8 || off + size > end) break;
        const type = buf.toString('ascii', off + 4, off + 8);
        if (type === 'avcC') {
          const spsLenOff = off + 8 + 6;
          return { off, spsLenOff, spsLen: buf.readUInt16BE(spsLenOff), ancestors: [off] };
        }
        const header = type === 'stsd' ? 16 : type === 'avc1' ? 86 : ['moov', 'trak', 'mdia', 'minf', 'stbl'].includes(type) ? 8 : -1;
        if (header > 0) {
          const hit = findAvcC(off + header, off + size);
          if (hit) { hit.ancestors.push(off); return hit; }
        }
        off += size;
      }
      return null;
    };
    const hit = findAvcC(0, buf.length);
    assert.ok(hit, 'avcC box not found');
    const spsStart = hit.spsLenOff + 2;
    const newSps = clearSpsBr(buf.subarray(spsStart, spsStart + hit.spsLen));
    const delta = newSps.length - hit.spsLen;
    buf.writeUInt16BE(newSps.length, hit.spsLenOff);
    for (const anc of hit.ancestors) buf.writeUInt32BE(buf.readUInt32BE(anc) + delta, anc);
    await writeFile(patched, Buffer.concat([buf.subarray(0, spsStart), newSps, buf.subarray(spsStart + hit.spsLen)]));
    await ffmpeg('-i', patched, '-c', 'copy', '-movflags', '+faststart', dstMp4);
    await Promise.all([rm(moovEnd, { force: true }), rm(patched, { force: true })]);
  };

  await ffmpeg(
    '-f', 'lavfi', '-i', `testsrc2=s=${W}x${H}:r=${FPS}:d=6`,
    '-f', 'lavfi', '-i', 'aevalsrc=0.2*sin(2*PI*t*440):s=48000:d=6',
    '-vf', 'setsar=0,setparams=color_primaries=bt709:color_trc=bt709:colorspace=bt709',
    '-c:v', 'libx264', '-preset', 'ultrafast', '-crf', '22', '-g', '50', '-keyint_min', '50', '-sc_threshold', '0',
    '-bf', '1', '-x264-params', 'b-adapt=1:b-bias=-100',
    '-colorspace', 'bt709', '-color_primaries', 'bt709', '-color_trc', 'bt709', '-color_range', 'tv',
    '-c:a', 'aac', '-b:a', '128k', '-shortest', at('vt-like-raw.mp4'),
  );
  await stripBr(at('vt-like-raw.mp4'), at('vt-like-nobr.mp4'));

  // 1. Cut (non-keyframe cut inside GOP): must decode every expected frame via FFmpeg.
  const cut = await runSingle('vt-like-nobr.mp4', {
    parts: [
      { startUs: 0, endUs: 1_200_000 },
      { startUs: 2_800_000, endUs: 6_000_000 },
    ],
  }, { copy: 'auto' });
  assert.deepEqual([cut.copied, cut.fellBack], [true, null], `cut failed: ${JSON.stringify(cut)}`);
  const cutFrames = await rawFrames(cut.path);
  assert.equal(cutFrames.length, 110, `cut decoded ${cutFrames.length} frames, expected 110`);

  // 2. Timed caption overlay (2s..3s): must patch and decode all 150 frames via FFmpeg.
  const cap = await runSingle('vt-like-nobr.mp4', {}, {
    copy: 'auto',
    overlaySpecs: [{ color: '#cc3322', x: 0.1, y: 0.1, width: 0.3, height: 0.2, fromUs: 2 * S, untilUs: 3 * S }],
  });
  assert.deepEqual([cap.copied, cap.patch, cap.fellBack], [true, true, null], `caption failed: ${JSON.stringify(cap)}`);
  const capFrames = await rawFrames(cap.path);
  assert.equal(capFrames.length, 150, `caption decoded ${capFrames.length} frames, expected 150`);

  // 3. Joined 0-B-frame (no bitstream_restriction) + B-frame clip with a caption on the first clip:
  // every keyframe's inline SPS in the output must declare the exact same max_num_reorder_frames
  // so software decoders never bump DPB depth mid-stream at a patched bridge.
  const parseSpsReorder = (nalu) => {
    const rbsp = [];
    for (let i = 1, zeros = 0; i < nalu.length; i++) {
      const b = nalu[i];
      if (zeros === 2 && b === 3) { zeros = 0; continue; }
      rbsp.push(b);
      zeros = b === 0 ? zeros + 1 : 0;
    }
    let bit = 0;
    const totalBits = rbsp.length * 8;
    const u = (n) => {
      let v = 0;
      for (let k = 0; k < n; k++, bit++) v = (v << 1) | ((rbsp[bit >> 3] >> (7 - (bit & 7))) & 1);
      return v;
    };
    const ue = () => {
      let lz = 0;
      while (bit < totalBits && u(1) === 0) lz++;
      return lz === 0 ? 0 : ((1 << lz) - 1) + u(lz);
    };
    const se = () => { const k = ue(); return k & 1 ? (k + 1) >> 1 : -(k >> 1); };
    const skipHrd = () => {
      const cnt = ue() + 1;
      u(8);
      for (let i = 0; i < cnt; i++) { ue(); ue(); u(1); }
      u(20);
    };
    const HIGH = new Set([100, 110, 122, 244, 44, 83, 86, 118, 128, 138, 139, 134, 135]);
    const profile = u(8);
    u(16);
    ue();
    if (HIGH.has(profile)) {
      const cf = ue();
      if (cf === 3) u(1);
      ue(); ue(); u(1);
      if (u(1)) {
        const count = cf !== 3 ? 8 : 12;
        for (let i = 0; i < count; i++) {
          if (!u(1)) continue;
          const sz = i < 6 ? 16 : 64;
          for (let j = 0, last = 8, next = 8; j < sz; j++) {
            if (next !== 0) next = (last + se() + 256) & 255;
            last = next === 0 ? last : next;
          }
        }
      }
    }
    ue();
    const poc = ue();
    if (poc === 0) ue();
    else if (poc === 1) { u(1); se(); se(); const n = ue(); for (let i = 0; i < n; i++) se(); }
    const refs = ue();
    u(1); ue(); ue();
    if (!u(1)) u(1);
    u(1);
    if (u(1)) { ue(); ue(); ue(); ue(); }
    if (!u(1)) return null; // no VUI
    if (u(1) && u(8) === 255) u(32);
    if (u(1)) u(1);
    if (u(1)) { u(4); if (u(1)) u(24); }
    if (u(1)) { ue(); ue(); }
    if (u(1)) { u(32); u(32); u(1); }
    const nalHrd = u(1); if (nalHrd) skipHrd();
    const vclHrd = u(1); if (vclHrd) skipHrd();
    if (nalHrd || vclHrd) u(1);
    u(1);
    if (!u(1)) return null; // bitstream_restriction_flag == 0
    u(1); ue(); ue(); ue(); ue();
    const reorder = ue(), room = ue();
    assert.ok(room >= refs && room >= reorder, `SPS has room for ${room} pictures but needs ${refs} references and reorders ${reorder}`);
    return reorder;
  };
  // max_num_reorder_frames of every SPS that lies in a keyframe of `path`, null where one does not say it.
  const saidReorders = async (path) => {
    const { stdout } = await run('ffprobe', [
      '-v', 'error', '-select_streams', 'v:0', '-show_data', '-show_entries', 'packet=flags,data', '-of', 'json', path,
    ], { maxBuffer: 1 << 28 });
    const keyPkts = (JSON.parse(stdout).packets ?? []).filter((p) => String(p.flags || '').includes('K'));
    assert.ok(keyPkts.length >= 3, `expected >= 3 keyframes in joined output, got ${keyPkts.length}`);
    const reorders = [];
    for (let ki = 0; ki < keyPkts.length; ki++) {
      const hex = String(keyPkts[ki].data || '')
        .split('\n')
        .map((line) => {
          const m = line.match(/^[0-9a-f]+:\s+([0-9a-f ]+?)\s{2}/i);
          return m ? m[1].replace(/\s+/g, '') : '';
        })
        .join('');
      const pkt = Buffer.from(hex, 'hex');
      let off = 0;
      const found = [];
      while (off + 4 <= pkt.length) {
        const nl = pkt.readUInt32BE(off);
        off += 4;
        if (nl === 0 || off + nl > pkt.length) break;
        const nt = pkt[off] & 0x1f;
        if (nt >= 1 && nt <= 5) break;
        if (nt === 7) found.push(parseSpsReorder(pkt.subarray(off, off + nl)));
        off += nl;
      }
      if (ki === 0) assert.ok(found.length >= 1, 'first joined keyframe must carry a levelled leading SPS');
      reorders.push(...found);
    }
    return reorders;
  };
  await ffmpeg(
    '-f', 'lavfi', '-i', `testsrc2=s=${W}x${H}:r=${FPS}:d=6`,
    '-f', 'lavfi', '-i', 'aevalsrc=0.2*sin(2*PI*t*660):s=48000:d=6',
    '-vf', 'setsar=0,setparams=color_primaries=bt709:color_trc=bt709:colorspace=bt709',
    '-c:v', 'libx264', '-preset', 'ultrafast', '-crf', '22', '-g', '50', '-keyint_min', '50', '-sc_threshold', '0',
    '-bf', '2', '-b_strategy', '0',
    '-colorspace', 'bt709', '-color_primaries', 'bt709', '-color_trc', 'bt709', '-color_range', 'tv',
    '-c:a', 'aac', '-b:a', '128k', '-shortest', at('vt-bframes.mp4'),
  );
  // Supply the last picture ourselves so this also exercises the Mac playback failure on machines without
  // VideoToolbox. The encoder uses five references but leaves the buffer size unsaid. The source allows four.
  const { stdout: idr } = await ffmpeg(
    '-f', 'lavfi', '-i', `color=blue:s=${W}x${H}:r=${FPS}`, '-frames:v', '1',
    '-c:v', 'libx264', '-refs', '5', '-bf', '0', '-f', 'h264', '-',
  );
  const next = idr.indexOf(Buffer.from([0, 0, 0, 1]), 4);
  assert.ok(next > 4 && (idr[4] & 31) === 7);
  const bridge = Buffer.concat([idr.subarray(0, 4), clearSpsBr(idr.subarray(4, next)), idr.subarray(next)]);
  const ff = await engineInNode();
  const output = await openOutput(null, null, 'memory');
  const job = ff.openJob(new Film(new Uint8Array(await readFile(at('vt-bframes.mp4')))), output, {
    parts: [{ startUs: 0, endUs: 4 * S + S / FPS, speed: 1 }], copy: COPY.PICTURES | COPY.SMART_VIDEO,
    video: true, audio: false, decodeOutside: false, encodeOutside: false,
    width: 0, height: 0, fpsNum: 0, fpsDen: 0, videoBitRate: 0, audioBitRate: 0, videoFilters: '', audioFilters: '',
  });
  try {
    job.setCopyWindow(0, 4 * S);
    while (job.step() !== STEP.DONE) { /* copy two GOPs */ }
    job.writeBridgePacket(bridge, 4 * S, S / FPS, true);
    job.finish();
  } finally {
    job.close();
  }
  const five = at('five-refs.mp4');
  await writeFile(five, new Uint8Array(await (await output.close()).arrayBuffer()));
  assert.equal((await rawFrames(five)).length, 101);
  assert.ok((await saidReorders(five)).length >= 3);

  const joined = await runJoined(['vt-like-nobr.mp4', 'vt-bframes.mp4'], {
    canvas: { width: W, height: H, fps: FPS },
    parts: [
      { file: 1, startUs: 0, endUs: 4 * S },
      { file: 2, startUs: 0, endUs: 4 * S },
    ],
  }, {
    copy: 'auto',
    overlaySpecs: [{ color: '#cc3322', x: 0.1, y: 0.1, width: 0.3, height: 0.2, fromUs: S, untilUs: 1_800_000 }],
  });
  assert.deepEqual([joined.copied, joined.patch, joined.fellBack], [true, true, null], `joined failed: ${JSON.stringify(joined)}`);
  const reorders = await saidReorders(joined.path);
  assert.ok(reorders.length >= 3 && reorders.every((r) => r !== null && r >= 1 && r === reorders[0]),
    `joined keyframe SPS max_num_reorder_frames must all match (>= 1), got ${JSON.stringify(reorders)}`);

  // 4. The same join with a clip whose B-frames, two deep, begin late. An MPEG-TS, FLV, Matroska or fragmented MP4 has no
  // table of all times: FFmpeg guesses the depth from the first few pictures, here 0, and a decoder without hardware drops
  // every picture that comes later than the SPS says.
  const lateBFrames = async (name, from, seconds) => {
    await ffmpeg(
      '-f', 'lavfi', '-i', `testsrc2=s=${W}x${H}:r=${FPS}:d=${seconds}`,
      '-f', 'lavfi', '-i', `aevalsrc=0.2*sin(2*PI*t*550):s=48000:d=${seconds}`,
      '-vf', 'setsar=0,setparams=color_primaries=bt709:color_trc=bt709:colorspace=bt709',
      '-c:v', 'libx264', '-preset', 'ultrafast', '-crf', '22', '-bf', '3',
      '-x264-params', 'keyint=50:min-keyint=1:scenecut=0:b-adapt=0:b-pyramid=normal',
      '-force_key_frames', `expr:lt(t,${from})*not(mod(n,2))`, // no room for B-frames before that
      '-colorspace', 'bt709', '-color_primaries', 'bt709', '-color_trc', 'bt709', '-color_range', 'tv',
      '-c:a', 'aac', '-b:a', '128k', '-shortest', at(`${name}-raw.mp4`),
    );
    await stripBr(at(`${name}-raw.mp4`), at(`${name}.mp4`));
  };
  const containers = {
    mp4: ['mp4'], ts: ['ts'], flv: ['flv'], mkv: ['mkv'], fragments: ['mp4', '-movflags', 'frag_keyframe+empty_moov+default_base_moof'],
  };
  const joinedIn = async (container, name, seconds) => {
    const [end, ...how] = containers[container];
    const files = await Promise.all(['vt-like-nobr', name].map(async (one) => {
      const copy = `${one}-${container}.${end}`;
      await ffmpeg('-i', at(`${one}.mp4`), '-c', 'copy', ...how, at(copy));
      return copy;
    }));
    return runJoined(files, {
      canvas: { width: W, height: H, fps: FPS },
      parts: [
        { file: 1, startUs: 0, endUs: 2 * S },
        { file: 2, startUs: 0, endUs: seconds * S },
      ],
    }, { copy: 'auto' });
  };
  await lateBFrames('late-b', 1, 5);
  for (const container of Object.keys(containers)) {
    const late = await joinedIn(container, 'late-b', 4);
    // FFmpeg writes no edit list into such fragments: there the pictures begin one and two later than the sound.
    assert.equal((await rawFrames(late.path)).length, container === 'fragments' ? 147 : 150, `${container}: pictures`);
    if (container === 'mkv') {
      // Matroska has no dts, and those that FFmpeg makes up for a depth of 0 are no use: encoded whole.
      assert.deepEqual([late.copied, late.fellBack], [false, "the input's packets lack the times a copy needs"], `mkv: ${JSON.stringify(late)}`);
      continue;
    }
    assert.deepEqual([late.copied, late.fellBack], [true, null], `${container}: ${JSON.stringify(late)}`);
    const said = await saidReorders(late.path);
    assert.ok(said.every((r) => r === 2), `${container}: every SPS must say 2, got ${JSON.stringify(said)}`);
  }

  // 5. B-frames that begin behind what is read beforehand: a joined copy would already have said less, so it is encoded whole.
  await lateBFrames('far-b', 25, 28);
  const far = await joinedIn('ts', 'far-b', 28);
  assert.deepEqual([far.copied, /further out of order/.test(far.fellBack)], [false, true], `far-b: ${JSON.stringify(far)}`);
  assert.equal((await rawFrames(far.path)).length, 750, 'far-b: pictures');
});

/** Each packet of the video as it lies in the file, by the number of its frame. */
async function packetsOf(path) {
  const [{ stdout }, all] = await Promise.all([
    run('ffprobe', ['-v', 'error', '-select_streams', 'v:0', '-show_entries', 'packet=pts_time,pos,size', '-of', 'json', path], { maxBuffer: 1 << 27 }),
    readFile(path),
  ]);
  return new Map(JSON.parse(stdout).packets.map((p) => [Math.round(Number(p.pts_time) * FPS), all.subarray(Number(p.pos), Number(p.pos) + Number(p.size))]));
}

/** By how many pixels, in the corner where it is most, what `b` shows lies elsewhere than in `a`: moved and made larger, by least squares. */
function movedBy(a, b) {
  const sums = Array.from({ length: 3 }, () => [0, 0, 0, 0]);
  for (let y = 1; y < H - 1; y++) {
    for (let x = 1; x < W - 1; x++) {
      const i = y * W + x;
      const [gx, gy] = [(a[i + 1] - a[i - 1]) / 2, (a[i + W] - a[i - W]) / 2];
      const row = [gx, gy, (gx * (x - W / 2) + gy * (y - H / 2)) / (W / 2), a[i] - b[i]];
      for (let j = 0; j < 3; j++) for (let k = 0; k < 4; k++) sums[j][k] += row[j] * row[k];
    }
  }
  for (let j = 0; j < 3; j++) {
    for (let k = 0; k < 3; k++) {
      if (k === j) continue;
      const by = sums[k][j] / sums[j][j];
      for (let n = j; n < 4; n++) sums[k][n] -= by * sums[j][n];
    }
  }
  const [right, down, larger] = sums.map((row, j) => row[3] / row[j]);
  return Math.hypot(Math.abs(right) + Math.abs(larger), Math.abs(down) + Math.abs(larger) * (H / W));
}

const near = (from, until, x, y, width = 0.5) => ({ fromUs: from * S, untilUs: until * S, x, y, width, easeUs: 0.4 * S });

// Of each the seconds that are made anew, and from which second of the film on the others are copied. No picture of the film needs a
// later one, so what is copied may end anywhere, but it begins with a key picture, and there is one every 2 s.
const JOINED = { canvas: { width: W, height: H, fps: FPS }, parts: [{ file: 1, startUs: 0, endUs: 12 * S }] };
const ZOOMED = {
  'two zooms with copied pictures between them': {
    edit: { zooms: [near(2.2, 3.8, 0.1, 0.2), near(8.2, 9.8, 0.55, 0.4, 0.4)] },
    anew: [[2.24, 4], [8.24, 10]], copied: [[0, 2.24, 0], [4, 8.24, 4], [10, 12, 10]],
  },
  'a zoom that is there in the first frame': { edit: { zooms: [{ ...near(0, 1.6, 0.4, 0.1), easeUs: 0 }] }, anew: [[0, 2]], copied: [[2, 12, 2]] },
  'a zoom that sets out from the first frame': { edit: { zooms: [near(0, 1.6, 0.4, 0.1)] }, anew: [[0.04, 2]], copied: [[0, 0.04, 0], [2, 12, 2]] },
  'a zoom that is over with the last frame': { edit: { zooms: [near(10.4, 12, 0.3, 0.45)] }, anew: [[10.44, 12]], copied: [[0, 10.44, 0]] },
  'a zoom over a cut': {
    edit: { parts: [{ startUs: 0, endUs: 6 * S }, { startUs: 8 * S, endUs: 12 * S }], zooms: [near(5.2, 6.8, 0.2, 0.3)] },
    anew: [[5.24, 8]], copied: [[0, 5.24, 0], [8, 10, 10]],
  },
  'a zoom over a transition': {
    edit: { ...JOINED, parts: [...JOINED.parts, { file: 2, startUs: 0, endUs: 12 * S, enter: { kind: 'dissolve', lengthUs: 0.4 * S } }], zooms: [near(11.3, 12.9, 0.25, 0.15)] },
    anew: [[11.32, 14]], copied: [[0, 11.32, 0], [14, 24, 2]],
  },
  'a zoom in a part that is slower, and one in a part that is faster': {
    edit: {
      parts: [{ startUs: 0, endUs: 4 * S }, { startUs: 4 * S, endUs: 5 * S, speed: 0.5 }, { startUs: 6 * S, endUs: 8 * S }, { startUs: 8 * S, endUs: 10 * S, speed: 2 }, { startUs: 10 * S, endUs: 12 * S }],
      zooms: [near(4.3, 5.7, 0.1, 0.5), near(8.1, 8.9, 0.5, 0.2)],
    },
    anew: [[4, 6], [8, 9]], copied: [[0, 4, 0], [6, 8, 6], [9, 11, 10]],
  },
  'a zoom with another picture in it and an image on it': {
    edit: { ...JOINED, over: [{ file: 2, startUs: 3 * S, endUs: 4 * S, atUs: 6.7 * S, box: { x: 0.55, y: 0.5, width: 0.4, height: 0.4 } }], zooms: [near(6.2, 7.8, 0.3, 0.2)] },
    options: { overlaySpecs: [{ color: '#22aa44', x: 0.05, y: 0.1, width: 0.3, height: 0.2, fromUs: 6.5 * S, untilUs: 7.3 * S }] },
    anew: [[6.24, 8]], copied: [[0, 6.24, 0], [8, 12, 8]],
  },
};
for (const [what, { edit, options = {}, anew, copied }] of Object.entries(ZOOMED)) {
  test(`${what}: only what it touches is made anew, each frame as in a whole export, and the rest is the very packets of the film`, async () => {
    const make = (edit, more) => (edit.parts?.[0].file ? runJoined(['clip-a.mp4', 'clip-a.mp4'], edit, { ...options, ...more }) : runSingle('clip-a.mp4', edit, { ...options, ...more }));
    // With a canvas a whole export has the colours of BT.709 like the film, and else what the browser's encoder makes of them.
    const [some, all] = [await make(edit, { videoBitRate: 8e6 }), await make({ ...edit, canvas: JOINED.canvas }, { videoBitRate: 8e6, copy: 'never' })];
    assert.deepEqual([some.plan.copy.possible, some.plan.copy.patch, some.copied, some.patch, some.fellBack, all.copied], [true, true, true, true, null, false]);
    const frames = ([from, until]) => [Math.round(from * FPS), Math.round(until * FPS)];
    const many = (list) => list.map(frames).reduce((sum, [from, until]) => sum + until - from, 0);
    assert.equal(some.encodedUs, (many(anew) * S) / FPS);
    const count = many(anew) + many(copied);
    const [got, want, packets, film] = await Promise.all([rawFrames(some.path), rawFrames(all.path), packetsOf(some.path), packetsOf(at('clip-a.mp4'))]);
    assert.deepEqual([got.length, want.length, packets.size], [count, count, count]);
    const rows = anew.map(frames).flatMap(([from, until]) => Array.from({ length: until - from }, (_, i) => from + i))
      .map((i) => ({ i, by: movedBy(want[i], got[i]), db: psnr(got[i], want[i]) }));
    if (process.env.LOOK) {
      const [far, bad] = [Math.max(...rows.map((r) => r.by)), Math.min(...rows.map((r) => r.db))];
      console.log(`${what}: at most ${far.toFixed(4)} px off, at least ${bad.toFixed(1)} dB, ${Math.round(some.ms)} ms against ${Math.round(all.ms)} ms`);
    }
    for (const { i, by, db } of rows) assert.ok(by <= 0.1 && db >= 38, `frame ${i}: ${by.toFixed(3)} px off, ${db.toFixed(1)} dB`);
    for (const [from, until, start] of copied.map(([from, until, start]) => [...frames([from, until]), start * FPS])) {
      for (let i = from; i < until; i++) {
        const [its, own] = [packets.get(i), film.get(i - from + start)];
        const more = its.length - own.length; // before a key picture its parameter sets are said again, behind an encoder that has others
        assert.ok(more >= 0 && its.subarray(more).equals(own), `packet ${i} is not the one of the film`);
        for (let j = 0; j < more; j += 4 + its.readUInt32BE(j)) assert.ok([7, 8].includes(its[j + 4] & 31), `packet ${i} has more than its parameter sets before it`);
      }
    }
  });
}

test('split-without-delete (1): copy window ending at mid-GOP split with another window after patches without fallback', async () => {
  const splitOverlay = await runSingle(
    'clip-a.mp4',
    { parts: [{ startUs: 0, endUs: 4_600_000 }, { startUs: 4_600_000, endUs: 12 * S }] },
    { overlaySpecs: [{ color: '#dd3344', x: 0.1, y: 0.1, width: 0.3, height: 0.2, fromUs: 4_600_000, untilUs: 7 * S }] },
  );
  assert.deepEqual([splitOverlay.copied, splitOverlay.patch, splitOverlay.fellBack], [true, true, null], `split+overlay: ${JSON.stringify(splitOverlay)}`);
  assert.equal((await rawFrames(splitOverlay.path)).length, 300);

  const splitColour = await runSingle(
    'clip-a.mp4',
    {
      parts: [
        { startUs: 0, endUs: 4_600_000 },
        { startUs: 4_600_000, endUs: 7 * S, brightness: 0.2 },
        { startUs: 7 * S, endUs: 12 * S },
      ],
    },
  );
  assert.deepEqual([splitColour.copied, splitColour.patch, splitColour.fellBack], [true, true, null], `split+colour: ${JSON.stringify(splitColour)}`);
  assert.equal((await rawFrames(splitColour.path)).length, 300);
});

let bframeReady = false;
async function ensureBframeClip() {
  if (bframeReady) return;
  await ensureSharedFiles('bframe', ['bframes-split-tail.mp4'], async (targetDir) => {
    await ffmpeg(
      '-f', 'lavfi', '-i', `testsrc2=s=${W}x${H}:r=${FPS}:d=12`,
      '-f', 'lavfi', '-i', 'aevalsrc=0.25*sin(2*PI*t*440):s=48000:d=12',
      '-vf', 'format=yuv420p,setparams=color_primaries=bt709:color_trc=bt709:colorspace=bt709',
      '-c:v', 'libx264', '-preset', 'ultrafast', '-crf', '22', '-g', '50', '-keyint_min', '50', '-sc_threshold', '0',
      '-bf', '2', '-b_strategy', '0',
      '-colorspace', 'bt709', '-color_primaries', 'bt709', '-color_trc', 'bt709', '-color_range', 'tv',
      '-c:a', 'aac', '-b:a', '128k', '-shortest', join(targetDir, 'bframes-split-tail.mp4'),
    );
  });
  bframeReady = true;
}

test('split-without-delete (2): last copy window ending in previous part (tail_patch_signaled) with another part after patches without fallback', async () => {
  await ensureBframeClip();
  // Last copy window [0, 7.0s) signals tail_patch_signaled in part 0 (end_us = 6.985s) when P177 (dts=6.96s, pts=7.08s) arrives,
  // while part 1 starts at 6.985s < 7.0s and carries the trailing edit [7.0s, 12.0s).
  const tailEnded = await runSingle(
    'bframes-split-tail.mp4',
    { parts: [{ startUs: 0, endUs: 6_985_000 }, { startUs: 6_985_000, endUs: 12 * S }] },
    { overlaySpecs: [{ color: '#22aa66', x: 0.2, y: 0.2, width: 0.3, height: 0.2, fromUs: 7 * S, untilUs: 12 * S }] },
  );
  assert.deepEqual([tailEnded.copied, tailEnded.patch, tailEnded.fellBack], [true, true, null], `tail-ended-in-prev-part: ${JSON.stringify(tailEnded)}`);
  const { stderr: tailErr } = await ffmpeg('-xerror', '-i', tailEnded.path, '-f', 'null', '-');
  assert.equal(tailErr.toString(), '', `tail-ended output had ffmpeg errors: ${tailErr.toString()}`);
  assert.equal((await rawFrames(tailEnded.path)).length, 300);
});

test('split-without-delete (3): B-frame clip with overlay from split cut to end patches without fallback', async () => {
  await ensureBframeClip();
  // Split at 6.985s (between P174 @ 6.96s and B175 @ 7.00s): overlay starting right at the split rounds up to 7.00s,
  // so part 0 decodes P177 (dts=6.96s, pts=7.08s >= end_cut=6.98s) and signals tail_patch_signaled before part 1 starts at 6.985s < 7.00s.
  const bframeTail = await runSingle(
    'bframes-split-tail.mp4',
    { parts: [{ startUs: 0, endUs: 6_985_000 }, { startUs: 6_985_000, endUs: 12 * S }] },
    { overlaySpecs: [{ color: '#3366ee', x: 0.15, y: 0.15, width: 0.3, height: 0.2, fromUs: 6_985_000, untilUs: 12 * S }] },
  );
  assert.deepEqual([bframeTail.copied, bframeTail.patch, bframeTail.fellBack], [true, true, null], `bframe-split-tail: ${JSON.stringify(bframeTail)}`);
  assert.equal((await rawFrames(bframeTail.path)).length, 300);
});

test('mirrored display matrix: upright rotation flips 90/270, refuses patch, and refuses copy join with unmirrored', async () => {
  await ffmpeg('-display_rotation', '90', '-display_hflip', '-i', at('clip-a.mp4'), '-c', 'copy', at('mirrored-90.mp4'));
  await ffmpeg('-display_rotation', '0', '-display_hflip', '-i', at('clip-a.mp4'), '-c', 'copy', at('mirrored-0.mp4'));
  const res = await page.run(async () => {
    const m90 = await engine.open(await bytes('mirrored-90.mp4'));
    const m0 = await engine.open(await bytes('mirrored-0.mp4'));
    const plain = await engine.open(await bytes('clip-a.mp4'));
    try {
      const s90 = m90.info.streams[m90.info.video];
      const s0 = m0.info.streams[m0.info.video];
      const ov = [{ image: await makeBadge('#cc2222'), x: 0.1, y: 0.1, width: 0.3, height: 0.2, fromUs: 0, untilUs: 2e6 }];
      const p0 = await m0.plan({}, { overlays: ov });
      const joined = engine.join({ 1: plain, 2: m0 });
      try {
        const pj = await joined.plan({
          parts: [
            { file: 1, startUs: 0, endUs: 4e6 },
            { file: 2, startUs: 0, endUs: 4e6 },
          ],
        });
        return {
          s90: { rotation: s90.rotation, mirrored: s90.mirrored },
          s0: { rotation: s0.rotation, mirrored: s0.mirrored },
          p0: p0.copy,
          pj: pj.copy,
        };
      } finally {
        await joined.close();
      }
    } finally {
      await plain.close();
      await m0.close();
      await m90.close();
    }
  });
  assert.deepEqual(res.s90, { rotation: 270, mirrored: true }, `mirrored-90 info: ${JSON.stringify(res.s90)}`);
  assert.deepEqual(res.s0, { rotation: 0, mirrored: true }, `mirrored-0 info: ${JSON.stringify(res.s0)}`);
  assert.equal(res.p0.possible, false, `mirrored-0 must refuse patch: ${JSON.stringify(res.p0)}`);
  assert.equal(res.p0.because, 'overlays', `mirrored-0 preserves base refusal: ${JSON.stringify(res.p0)}`);
  assert.equal(res.pj.possible, false, `mixed mirrored join must refuse copy: ${JSON.stringify(res.pj)}`);
  assert.equal(res.pj.because, 'changed', `mixed mirrored join refusal reason: ${JSON.stringify(res.pj)}`);
});

test('patch export keeps partial re-encode when volume is raised up to 12 with overlays', async () => {
  const edit = { volume: 10 };
  const overlaySpecs = [{ color: '#ff3300', w: 96, h: 36, x: 0.1, y: 0.1, width: 0.3, height: 0.2, fromUs: 2 * S, untilUs: 4 * S }];
  const res = await runSingle('clip-a.mp4', edit, { overlaySpecs });
  assert.equal(res.plan.copy.possible, true, JSON.stringify(res.plan.copy));
  assert.equal(res.plan.copy.patch, true, JSON.stringify(res.plan.copy));
  assert.equal(res.plan.copy.sound, 'encode', JSON.stringify(res.plan.copy));
  assert.equal(res.copied, true);
  assert.equal(res.patch, true);
  assert.equal(res.sound, 'encode');
  const { stderr } = await run('ffmpeg', ['-i', res.path, '-af', 'volumedetect', '-f', 'null', '-'], { encoding: 'utf8', maxBuffer: 1 << 24 });
  const maxDb = parseFloat(stderr.match(/max_volume:\s*(-?\d+\.\d+)\s*dB/)?.[1] ?? '0');
  assert.ok(maxDb > -6 && maxDb <= 0.1, `volume=10 patch export peak should be boosted and limited: ${maxDb} dB`);
});

let shortAudioReady = false;
async function ensureShortAudioClip() {
  if (shortAudioReady) return;
  await ensureSharedFiles('short-audio', ['short-audio-6s.mp4'], async (targetDir) => {
    // 40 s 720p25 low-bitrate H.264 (~400 kbps, 2 s closed GOP) whose AAC track ends 6 s early (34 s).
    await ffmpeg(
      '-f', 'lavfi', '-i', 'testsrc2=s=1280x720:r=25:d=40',
      '-f', 'lavfi', '-i', 'aevalsrc=0.25*sin(2*PI*440*t):s=48000:c=stereo:d=34',
      '-vf', 'format=yuv420p,setparams=color_primaries=bt709:color_trc=bt709:colorspace=bt709',
      '-c:v', 'libx264', '-preset', 'ultrafast', '-b:v', '400k', '-maxrate', '450k', '-bufsize', '800k',
      '-g', '50', '-keyint_min', '50', '-sc_threshold', '0', '-bf', '0',
      '-colorspace', 'bt709', '-color_primaries', 'bt709', '-color_trc', 'bt709', '-color_range', 'tv',
      '-c:a', 'aac', '-b:a', '128k', '-movflags', '+faststart',
      join(targetDir, 'short-audio-6s.mp4'),
    );
  });
  shortAudioReady = true;
}

test('short-audio clip: moving the audio-short tail to the front and grading it stays a partial re-encode without falling back', async () => {
  await ensureShortAudioClip();
  for (const [label, splitUs] of [['tail-34-40', 34 * S], ['tail-32-40', 32 * S]]) {
    const res = await runSingle('short-audio-6s.mp4', {
      parts: [
        { startUs: splitUs, endUs: 40 * S, brightness: 0.15 },
        { startUs: 0, endUs: splitUs },
      ],
    });
    assert.deepEqual(
      [res.plan.copy.possible, res.plan.copy.patch, res.plan.copy.sound],
      [true, true, 'encode'],
      `${label} plan: ${JSON.stringify(res.plan.copy)}`,
    );
    assert.deepEqual(
      [res.copied, res.patch, res.sound, res.fellBack],
      [true, true, 'encode', null],
      `${label} export: copied=${res.copied} patch=${res.patch} sound=${res.sound} fellBack=${res.fellBack} bytes=${res.bytes}`,
    );
    assert.ok(
      res.bytes <= res.plan.copy.bytes,
      `${label} actual bytes ${res.bytes} exceeded plan.copy.bytes ${res.plan.copy.bytes}`,
    );
    const { stderr } = await ffmpeg('-xerror', '-i', res.path, '-f', 'null', '-');
    assert.equal(stderr.toString(), '', `${label} output had ffmpeg errors: ${stderr.toString()}`);
    // Verify the moved tail keeps its silence gap and the following 34 s audio arrives at the expected offset.
    const { stdout: probeOut } = await run('ffprobe', [
      '-v', 'error', '-show_entries', 'stream=codec_type,duration', '-of', 'json', res.path,
    ], { encoding: 'utf8' });
    const streams = JSON.parse(probeOut).streams;
    const vDur = parseFloat(streams.find((s) => s.codec_type === 'video')?.duration ?? '0');
    const aDur = parseFloat(streams.find((s) => s.codec_type === 'audio')?.duration ?? '0');
    assert.ok(Math.abs(vDur - 40) < 0.2, `${label} video duration=${vDur}`);
    assert.ok(Math.abs(aDur - 40) < 0.3, `${label} audio duration=${aDur}`);
  }
  // Plain stream-copy reorder (no grading) also plans sound:'encode' up front and stays copy without fallback.
  const plain = await runSingle('short-audio-6s.mp4', {
    parts: [
      { startUs: 34 * S, endUs: 40 * S },
      { startUs: 0, endUs: 34 * S },
    ],
  });
  assert.deepEqual(
    [plain.plan.copy.possible, Boolean(plain.plan.copy.patch), plain.plan.copy.sound],
    [true, false, 'encode'],
    `plain-reorder plan: ${JSON.stringify(plain.plan.copy)}`,
  );
  assert.deepEqual(
    [plain.copied, plain.patch, plain.sound, plain.fellBack],
    [true, false, 'encode', null],
    `plain-reorder export: copied=${plain.copied} patch=${plain.patch} sound=${plain.sound} fellBack=${plain.fellBack}`,
  );
  assert.ok(
    plain.bytes <= plain.plan.copy.bytes,
    `plain-reorder actual bytes ${plain.bytes} exceeded plan.copy.bytes ${plain.plan.copy.bytes}`,
  );
});

test('short-audio clip: grading only the first 10 s never exceeds plan.copy.bytes under software encoding', async () => {
  await ensureShortAudioClip();
  for (const [label, options] of [['default-br', {}], ['capped-800k', { videoBitRate: 800_000 }]]) {
    const res = await runSingle('short-audio-6s.mp4', {
      parts: [
        { startUs: 0, endUs: 10 * S, brightness: 0.15 },
        { startUs: 10 * S, endUs: 40 * S },
      ],
    }, options);
    assert.deepEqual(
      [res.plan.copy.possible, res.plan.copy.patch, res.plan.copy.sound],
      [true, true, 'encode'],
      `first-10s (${label}) plan: ${JSON.stringify(res.plan.copy)}`,
    );
    assert.deepEqual(
      [res.copied, res.patch, res.sound, res.fellBack],
      [true, true, 'encode', null],
      `first-10s (${label}) export: copied=${res.copied} patch=${res.patch} sound=${res.sound} fellBack=${res.fellBack}`,
    );
    assert.ok(
      res.bytes <= res.plan.copy.bytes,
      `first-10s (${label}) actual bytes ${res.bytes} exceeded plan.copy.bytes ${res.plan.copy.bytes}`,
    );
    assert.ok(
      res.plan.copy.bytes < res.plan.bytes,
      `first-10s (${label}) partial estimate ${res.plan.copy.bytes} should remain below full estimate ${res.plan.bytes}`,
    );
    const { stderr } = await ffmpeg('-xerror', '-i', res.path, '-f', 'null', '-');
    assert.equal(stderr.toString(), '', `first-10s (${label}) output had ffmpeg errors: ${stderr.toString()}`);
  }
});

/** Mulberry32 deterministic PRNG for reproducible randomized plan-vs-export tests. */
function seededRng(seed) {
  let a = seed >>> 0;
  return () => {
    a = (a + 0x6d2b79f5) >>> 0;
    let t = Math.imul(a ^ (a >>> 15), 1 | a);
    t = (t + Math.imul(t ^ (t >>> 7), 61 | t)) ^ t;
    return ((t ^ (t >>> 14)) >>> 0) / 4294967296;
  };
}

/** Returns the list of MD5 payload hashes of all audio packets in `path`. */
async function audioPacketHashes(path) {
  const { stdout } = await run('ffprobe', [
    '-v', 'error', '-select_streams', 'a:0', '-show_packets', '-show_data_hash', 'md5',
    '-show_entries', 'packet=data_hash', '-of', 'csv=p=0', path,
  ], { encoding: 'utf8', maxBuffer: 1 << 26 });
  return stdout.trim().split('\n').map((s) => s.trim()).filter(Boolean);
}

test('plan() matches export() on seeded random edits across odd-audio clips', async () => {
  // Build 8 small 12 s clips covering every audio-copy edge case (late start, 3 s gap, dense clicks,
  // AAC-Main profile, unindexed short-audio MKV, MPEG-TS, and mismatched mono/44.1 kHz join).
  await ffmpeg(
    '-f', 'lavfi', '-i', `testsrc2=s=${W}x${H}:r=${FPS}:d=12`,
    '-vf', 'format=yuv420p,setparams=color_primaries=bt709:color_trc=bt709:colorspace=bt709:range=tv',
    '-c:v', 'libx264', '-preset', 'ultrafast', '-crf', '26', '-g', '50', '-keyint_min', '50', '-sc_threshold', '0', '-bf', '2',
    '-colorspace', 'bt709', '-color_primaries', 'bt709', '-color_trc', 'bt709', '-color_range', 'tv',
    at('odd-v.mp4'),
  );
  await ffmpeg(
    '-f', 'lavfi', '-i', 'anoisesrc=d=12:r=48000:a=0.3:seed=1:c=pink',
    '-af', 'tremolo=f=3:d=0.7,lowpass=f=6000', '-ac', '2', '-c:a', 'pcm_s16le', at('odd-n48.wav'),
  );
  await ffmpeg(
    '-f', 'lavfi', '-i', 'anoisesrc=d=12:r=44100:a=0.3:seed=2:c=pink',
    '-af', 'tremolo=f=3:d=0.7,lowpass=f=6000', '-ac', '1', '-c:a', 'pcm_s16le', at('odd-n44m.wav'),
  );
  await ffmpeg(
    '-f', 'lavfi', '-i', "aevalsrc='if(lt(mod(t,0.017),0.0006),0.9*sin(2*PI*3700*t),0)':s=48000:d=12",
    '-ac', '2', '-c:a', 'pcm_s16le', at('odd-clicks.wav'),
  );
  const aacArgs = ['-c:v', 'copy', '-c:a', 'aac', '-b:a', '96k', '-movflags', '+faststart'];
  await ffmpeg('-i', at('odd-v.mp4'), '-i', at('odd-n48.wav'), ...aacArgs, at('odd-full.mp4'));
  await ffmpeg('-i', at('odd-v.mp4'), '-t', '8.2', '-i', at('odd-n48.wav'), ...aacArgs, at('odd-short.mp4'));
  await ffmpeg('-i', at('odd-v.mp4'), '-itsoffset', (1024 / 48000 + 0.013).toFixed(6), '-i', at('odd-n48.wav'), ...aacArgs, '-t', '12', at('odd-late13.mp4'));
  await ffmpeg('-i', at('odd-full.mp4'), '-c', 'copy', '-bsf:a', 'setts=pts=if(gt(PTS\\,240000)\\,PTS+144000\\,PTS):dts=if(gt(PTS\\,240000)\\,PTS+144000\\,PTS)', at('odd-gap3.mp4'));
  await ffmpeg('-i', at('odd-v.mp4'), '-i', at('odd-clicks.wav'), ...aacArgs, at('odd-clicks.mp4'));
  await ffmpeg('-i', at('odd-v.mp4'), '-i', at('odd-n44m.wav'), ...aacArgs, at('odd-mono44.mp4'));
  await ffmpeg('-i', at('odd-short.mp4'), '-c', 'copy', at('odd-short.mkv'));
  await ffmpeg('-i', at('odd-full.mp4'), '-c', 'copy', at('odd-full.mkv'));
  await ffmpeg('-i', at('odd-full.mp4'), '-c', 'copy', '-movflags', '+frag_keyframe+empty_moov+default_base_moof', at('odd-full.frag.mp4'));
  await ffmpeg('-i', at('odd-full.mp4'), '-c', 'copy', at('odd-full.ts'));
  // As films are sent live: each second of sound comes 1.5 s before the pictures that it belongs to.
  await ffmpeg('-i', at('odd-full.mp4'), '-c', 'copy', '-audio_preload', '1500000', '-max_interleave_delta', '0', at('odd-ahead.mkv'));
  // Indexed MP4 with an 85 ms mid-run audio gap (4 AAC packets dropped at ~6 s): must stay sound:'copy' even under budget=0.
  await ffmpeg('-i', at('odd-full.mp4'), '-map', '0', '-c', 'copy', '-bsf:a', "noise=drop='between(n\\,280\\,283)'", '-movflags', '+faststart', at('odd-hole85.mp4'));
  // MKV whose audio runs 1 s past its 12 s video: end_copy() must not mistake the longer audio duration for truncation.
  await ffmpeg('-f', 'lavfi', '-i', 'anoisesrc=d=13:r=48000:a=0.3:seed=4:c=pink', '-ac', '2', '-c:a', 'pcm_s16le', at('odd-n13.wav'));
  await ffmpeg('-i', at('odd-v.mp4'), '-i', at('odd-n13.wav'), ...aacArgs, at('odd-longer-sound.mp4'));
  await ffmpeg('-i', at('odd-longer-sound.mp4'), '-c', 'copy', at('odd-longer-sound.mkv'));
  // Patch AAC-LC (0x11 0x90) -> AAC-Main (0x09 0x90) in esds to mirror odd-profile streams.
  const fullBytes = Buffer.from(await readFile(at('odd-full.mp4')));
  const esdsIdx = fullBytes.indexOf('esds');
  assert.ok(esdsIdx >= 0, 'odd-full.mp4 must contain esds');
  const ascIdx = fullBytes.indexOf(Buffer.from([0x11, 0x90]), esdsIdx);
  assert.ok(ascIdx > esdsIdx && ascIdx - esdsIdx < 64, 'expected 48kHz stereo AAC-LC ASC in esds');
  fullBytes[ascIdx] = 0x09;
  await writeFile(at('odd-main.mp4'), fullBytes);

  const hashSets = new Map();
  const getHashes = async (name) => {
    const key = ['odd-full.ts', 'odd-full.mkv', 'odd-full.frag.mp4', 'odd-ahead.mkv'].includes(name) ? 'odd-full.mp4' : name;
    if (!hashSets.has(key)) hashSets.set(key, new Set(await audioPacketHashes(at(key))));
    return hashSets.get(key);
  };

  // Explicit regressions:
  // 1) Indexed MP4 with an 85 ms mid-run audio gap stays sound:'copy' under both default budget and budget=0.
  for (const budget of [-1, 0]) {
    for (const [tag, edit] of [
      ['cut-head', { parts: [{ startUs: 2 * S, endUs: 12 * S }] }],
      ['patch-head', { parts: [{ startUs: 0, endUs: 2 * S, brightness: 0.15 }, { startUs: 2 * S, endUs: 12 * S }] }],
    ]) {
      const res = await runSingle('odd-hole85.mp4', edit, budget === 0 ? { soundPlanBudget: 0 } : {});
      assert.deepEqual([res.plan.copy.possible, res.plan.copy.sound], [true, 'copy'], `odd-hole85 ${tag} budget=${budget} plan=${JSON.stringify(res.plan.copy)}`);
      assert.deepEqual([res.copied, res.sound, res.fellBack], [true, 'copy', null], `odd-hole85 ${tag} budget=${budget} did=${JSON.stringify({ copied: res.copied, sound: res.sound, fellBack: res.fellBack })}`);
      noMoreThanSaid(res, `odd-hole85 ${tag} budget=${budget}`);
    }
  }
  // 2) Unindexed MKV & fragmented MP4 with budget=0 jump to tail cleanly (1024-sample grid snap) and keep sound:'copy',
  //    also where the sound lies ahead of the pictures: behind the jump to a part, and to its tail, the plan has to look for it
  //    as the export does.
  for (const clip of ['odd-full.mkv', 'odd-full.frag.mp4', 'odd-ahead.mkv']) {
    for (const [tag, edit] of [
      ['cut-head', { parts: [{ startUs: 2 * S, endUs: 12 * S }] }],
      ['mid-cut', { parts: [{ startUs: 0, endUs: 4 * S }, { startUs: 8 * S, endUs: 12 * S }] }],
      ['patch-head', { parts: [{ startUs: 0, endUs: 2 * S, brightness: 0.15 }, { startUs: 2 * S, endUs: 12 * S }] }],
    ]) {
      const res = await runSingle(clip, edit, { soundPlanBudget: 0 });
      assert.deepEqual([res.plan.copy.possible, res.plan.copy.sound], [true, 'copy'], `${clip} ${tag} budget=0 plan=${JSON.stringify(res.plan.copy)}`);
      assert.deepEqual([res.copied, res.sound, res.fellBack], [true, 'copy', null], `${clip} ${tag} budget=0 export`);
      noMoreThanSaid(res, `${clip} ${tag} budget=0`);
      const outHashes = await audioPacketHashes(res.path);
      const srcSet = await getHashes(clip);
      const matched = outHashes.filter((h) => srcSet.has(h)).length;
      assert.ok(matched / outHashes.length >= 0.8, `${clip} ${tag} budget=0 matched only ${matched}/${outHashes.length}`);
    }
  }
  // 3) MKV whose audio is 1 s longer than its video copies without false truncation fallback.
  for (const [tag, edit] of [
    ['whole', { parts: [{ startUs: 0, endUs: 13 * S }] }],
    ['cut-head', { parts: [{ startUs: 2 * S, endUs: 13 * S }] }],
    ['patch-head', { parts: [{ startUs: 0, endUs: 2 * S, brightness: 0.15 }, { startUs: 2 * S, endUs: 13 * S }] }],
  ]) {
    const res = await runSingle('odd-longer-sound.mkv', edit, { soundPlanBudget: 0 });
    assert.deepEqual([res.plan.copy.possible, res.plan.copy.sound], [true, 'copy'], `odd-longer-sound.mkv ${tag} plan=${JSON.stringify(res.plan.copy)}`);
    assert.deepEqual([res.copied, res.sound, res.fellBack], [true, 'copy', null], `odd-longer-sound.mkv ${tag} export`);
    noMoreThanSaid(res, `odd-longer-sound.mkv ${tag}`);
  }

  const rng = seededRng(0x5152026);
  const pick = (arr) => arr[Math.floor(rng() * arr.length)];
  const randInt = (lo, hi) => lo + Math.floor(rng() * (hi - lo + 1));

  // Fixed-seed randomized suite: single-file edits across all odd-audio fixtures (run at BOTH default 16 MiB
  // budget and budget=0 to force unindexed tail-jump) + 4 multi-file joins.
  const clips = ['odd-full.mp4', 'odd-full.mkv', 'odd-full.frag.mp4', 'odd-hole85.mp4', 'odd-late13.mp4', 'odd-gap3.mp4', 'odd-clicks.mp4', 'odd-short.mkv', 'odd-full.ts', 'odd-main.mp4', 'odd-mono44.mp4'];
  const cases = [];
  for (let i = 0; i < 22; i++) {
    const clip = i < clips.length ? clips[i] : i < clips.length * 2 ? clips[i - clips.length] : pick(clips);
    const kind = i < clips.length ? (i % 3) : randInt(0, 3);
    let edit;
    if (kind === 0) {
      // Whole-file copy (exercises COPY_ALL on .ts / odd-main / odd-late13 / odd-gap3).
      edit = { parts: [{ startUs: 0, endUs: 12 * S }] };
    } else if (kind === 1) {
      // Two-part cut/reorder with random keyframe or mid-GOP boundaries.
      const a0 = pick([0, 2, 4]) * S + pick([0, 400_000]);
      const a1 = Math.min(12 * S, a0 + randInt(3, 5) * S);
      const b0 = pick([0, 2, 6, 8]) * S;
      const b1 = Math.min(12 * S, b0 + randInt(3, 4) * S);
      edit = { parts: [{ startUs: a0, endUs: a1 }, { startUs: b0, endUs: b1 }] };
    } else if (kind === 2) {
      // Partial re-encode (patch): one short graded part + one untouched part.
      const cut = pick([2, 4]) * S;
      edit = rng() < 0.5
        ? { parts: [{ startUs: 0, endUs: cut, brightness: 0.15 }, { startUs: cut, endUs: 12 * S }] }
        : { parts: [{ startUs: 12 * S - cut, endUs: 12 * S, brightness: 0.15 }, { startUs: 0, endUs: 12 * S - cut }] };
    } else {
      // Single interior cut starting at 0 or mid-clip.
      const s = pick([0, 2 * S, 2_500_000, 4 * S]);
      const e = Math.min(12 * S, s + randInt(5, 8) * S);
      edit = { parts: [{ startUs: s, endUs: e }] };
    }
    cases.push({ label: `single#${i}:${clip}:k${kind}`, films: [clip], edit, soundPlanBudget: i >= clips.length ? 0 : undefined });
  }
  // Multi-file joins: compatible pair, mismatched sample-rate/channel pair, and odd-audio + clean pair.
  for (const [j, [f1, f2]] of [
    ['odd-full.mp4', 'odd-full.mp4'],
    ['odd-full.mp4', 'odd-mono44.mp4'],
    ['odd-late13.mp4', 'odd-full.mp4'],
    ['odd-short.mkv', 'odd-full.mp4'],
  ].entries()) {
    const cut1 = pick([4, 6]) * S;
    const cut2 = pick([4, 6]) * S;
    const grade = j % 2 === 1;
    cases.push({
      label: `join#${j}:${f1}+${f2}`,
      films: [f1, f2],
      edit: {
        parts: [
          { file: 1, startUs: 0, endUs: cut1, ...(grade ? { brightness: 0.12 } : {}) },
          { file: 2, startUs: 0, endUs: cut2 },
        ],
      },
    });
  }

  let sawCopy = 0;
  let sawEncode = 0;
  let sawPatch = 0;
  for (const c of cases) {
    const opts = c.soundPlanBudget !== undefined ? { soundPlanBudget: c.soundPlanBudget } : {};
    const res = c.films.length === 1 ? await runSingle(c.films[0], c.edit, opts) : await runJoined(c.films, c.edit);
    const p = res.plan.copy;
    assert.equal(res.copied, p.possible, `${c.label}: possible=${p.possible} vs copied=${res.copied} (because=${res.because}, fellBack=${res.fellBack})`);
    assert.equal(res.patch, Boolean(p.patch), `${c.label}: plan.patch=${p.patch} vs export.patch=${res.patch}`);
    assert.equal(res.sound, p.sound, `${c.label}: plan.sound=${p.sound} vs export.sound=${res.sound} (fellBack=${res.fellBack})`);
    if (p.possible) {
      assert.equal(res.encodedUs, p.encodedUs, `${c.label}: encodedUs ${res.encodedUs} vs ${p.encodedUs}`);
      assert.equal(res.fellBack, null, `${c.label}: unexpected fallback: ${res.fellBack}`);
      noMoreThanSaid(res, c.label);
      if (p.patch) sawPatch++;
      // Verify output audio packets actually match what plan.copy.sound promised.
      const outHashes = await audioPacketHashes(res.path);
      assert.ok(outHashes.length > 0, `${c.label}: expected audio packets in output`);
      const srcSets = await Promise.all(c.films.map(getHashes));
      const matched = outHashes.filter((h) => srcSets.some((s) => s.has(h))).length;
      const ratio = matched / outHashes.length;
      if (p.sound === 'copy') {
        sawCopy++;
        assert.ok(ratio >= 0.5, `${c.label}: promised sound='copy' but only ${(ratio * 100).toFixed(1)}% (${matched}/${outHashes.length}) audio packets matched source`);
      } else if (p.sound === 'encode') {
        sawEncode++;
        assert.ok(ratio <= 0.05, `${c.label}: promised sound='encode' but ${(ratio * 100).toFixed(1)}% (${matched}/${outHashes.length}) audio packets matched source`);
      }
    }
  }
  assert.ok(sawCopy >= 4 && sawEncode >= 6 && sawPatch >= 3, `expected coverage: sawCopy=${sawCopy} sawEncode=${sawEncode} sawPatch=${sawPatch}`);
});
