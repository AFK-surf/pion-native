// Real-browser tests for speech denoising (RNNoise v0.1.1 Wasm): `node --test test/denoise.test.mjs`.

import assert from 'node:assert/strict';
import { execFile } from 'node:child_process';
import { createServer } from 'node:http';
import { mkdtemp, rm, writeFile } from 'node:fs/promises';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import { after, before, test } from 'node:test';
import { promisify } from 'node:util';
import { launch } from './chrome.mjs';
import { serve } from '../serve.mjs';

const run = promisify(execFile);
const ffmpeg = (...args) => run('ffmpeg', ['-v', 'error', '-y', ...args], { encoding: 'buffer', maxBuffer: 1 << 28 });

let dir, server, chrome, page;

/** Measures per-channel RMS dBFS of `[startSec, endSec]` from an audio/video file via ffmpeg PCM float dump. */
async function rmsDb(filePath, startSec, durSec) {
  const { stdout } = await ffmpeg('-ss', String(startSec), '-t', String(durSec), '-i', filePath, '-ar', '48000', '-f', 'f32le', '-');
  const samples = new Float32Array(stdout.buffer, stdout.byteOffset, stdout.byteLength >> 2);
  let sum = 0;
  for (let i = 0; i < samples.length; i++) sum += samples[i] * samples[i];
  const rms = Math.sqrt(sum / Math.max(1, samples.length));
  return 20 * Math.log10(Math.max(rms, 1e-9));
}

/** Extracts mono 48 kHz Float32 PCM aligned to container t=0 (honouring stream start_time / gaps) via ffmpeg. */
async function readPcm48k(filePath) {
  const { stdout } = await ffmpeg('-i', filePath, '-af', 'aresample=async=1:first_pts=0', '-ac', '1', '-ar', '48000', '-f', 'f32le', '-');
  return new Float32Array(stdout.buffer, stdout.byteOffset, stdout.byteLength >> 2);
}

/**
 * Finds the lag in milliseconds where `sig` best correlates with `ref` (positive lag means `sig` is delayed relative
 * to `ref`; negative lag means `sig` is early relative to `ref`). Uses 8x-decimated coarse search + 1-sample fine search.
 */
function crossCorrLagMs(ref, sig, sampleRate = 48000, maxLagMs = 1500) {
  const score = (a, b, lag) => {
    const startA = Math.max(0, -lag);
    const startB = Math.max(0, lag);
    const n = Math.min(a.length - startA, b.length - startB);
    if (n <= 0) return -1;
    let dot = 0;
    let eA = 0;
    let eB = 0;
    for (let i = 0; i < n; i++) {
      const x = a[startA + i];
      const y = b[startB + i];
      dot += x * y;
      eA += x * x;
      eB += y * y;
    }
    return eA > 1e-12 && eB > 1e-12 ? dot / Math.sqrt(eA * eB) : 0;
  };
  const dec = 8;
  const decimate = (arr) => {
    const out = new Float32Array(Math.floor(arr.length / dec));
    for (let i = 0; i < out.length; i++) {
      let s = 0;
      const base = i * dec;
      for (let k = 0; k < dec; k++) s += arr[base + k];
      out[i] = s / dec;
    }
    return out;
  };
  const refC = decimate(ref);
  const sigC = decimate(sig);
  const maxLagC = Math.round(((maxLagMs / 1000) * sampleRate) / dec);
  let bestLagC = 0;
  let bestScoreC = -Infinity;
  for (let lag = -maxLagC; lag <= maxLagC; lag += 2) {
    const s = score(refC, sigC, lag);
    if (s > bestScoreC) {
      bestScoreC = s;
      bestLagC = lag;
    }
  }
  const maxLag = Math.round((maxLagMs / 1000) * sampleRate);
  const center = bestLagC * dec;
  const lo = Math.max(-maxLag, center - dec * 4);
  const hi = Math.min(maxLag, center + dec * 4);
  let bestLag = center;
  let bestScore = -Infinity;
  for (let lag = lo; lag <= hi; lag++) {
    const s = score(ref, sig, lag);
    if (s > bestScore) {
      bestScore = s;
      bestLag = lag;
    }
  }
  return { lagMs: (bestLag * 1000) / sampleRate, corr: bestScore };
}

before(async () => {
  dir = await mkdtemp(join(tmpdir(), 'ffmpeg-web-denoise-'));
  // 4 s H.264 + AAC clip: 0..2 s broadband pink noise (-22 dBFS), 2..4 s loud voiced harmonics + same noise. The noise has a
  // seed, since RNNoise takes some for speech in part: of the first 24 it brings 23 down by 27 to 54 dB and the ninth by 11.
  await ffmpeg(
    '-f', 'lavfi', '-i', 'testsrc2=s=320x180:r=25:d=4',
    '-f', 'lavfi', '-i', 'anoisesrc=color=pink:amplitude=0.15:r=48000:d=4:seed=1',
    '-f', 'lavfi', '-i', "aevalsrc='if(gte(t,2),0.35*(sin(2*PI*180*t)+0.6*sin(2*PI*360*t)+0.35*sin(2*PI*540*t)),0)':s=48000:d=4",
    '-filter_complex', '[1:a][2:a]amix=inputs=2:normalize=0,aformat=channel_layouts=stereo[a]',
    '-map', '0:v', '-map', '[a]',
    '-c:v', 'libx264', '-pix_fmt', 'yuv420p', '-g', '25', '-c:a', 'aac', '-b:a', '128k',
    join(dir, 'noisy.mp4'),
  );
  await ffmpeg(
    '-f', 'lavfi', '-i', 'testsrc2=s=320x180:r=25:d=1',
    '-c:v', 'libx264', '-pix_fmt', 'yuv420p', '-g', '25',
    join(dir, 'silent.mp4'),
  );
  // Constant -18 dBFS sine music track for denoise + duck + warmDuck verification.
  await ffmpeg(
    '-f', 'lavfi', '-i', 'sine=frequency=440:sample_rate=48000:duration=4',
    '-af', 'volume=0.18', '-c:a', 'aac', '-b:a', '128k',
    join(dir, 'music.m4a'),
  );

  // Sync fixtures: aperiodic voiced harmonic bursts (unique spacing & pitch so cross-correlation has one unique peak).
  const burstExpr = [
    'if(between(t,0.20,0.35),0.4*(sin(2*PI*180*t)+0.6*sin(2*PI*360*t)+0.35*sin(2*PI*540*t)),0)',
    '+if(between(t,0.85,1.02),0.4*(sin(2*PI*220*t)+0.6*sin(2*PI*440*t)+0.35*sin(2*PI*660*t)),0)',
    '+if(between(t,1.65,1.82),0.4*(sin(2*PI*160*t)+0.6*sin(2*PI*320*t)+0.35*sin(2*PI*480*t)),0)',
    '+if(between(t,2.75,2.92),0.4*(sin(2*PI*250*t)+0.6*sin(2*PI*500*t)+0.35*sin(2*PI*750*t)),0)',
    '+if(between(t,3.45,3.62),0.4*(sin(2*PI*195*t)+0.6*sin(2*PI*390*t)+0.35*sin(2*PI*585*t)),0)',
  ].join('');
  // 1) Audio starts 0.5 s after video (MP4 & MKV).
  for (const ext of ['mp4', 'mkv']) {
    await ffmpeg(
      '-f', 'lavfi', '-i', 'testsrc2=s=160x90:r=25:d=4',
      '-itsoffset', '0.5', '-f', 'lavfi', '-i', `aevalsrc='${burstExpr}':s=48000:d=3.5`,
      '-c:v', 'libx264', '-pix_fmt', 'yuv420p', '-g', '25', '-c:a', 'aac', '-b:a', '128k',
      join(dir, `late_audio.${ext}`),
    );
  }
  // 2) Audio has a 1.0 s mid-stream PTS gap (1.5..2.5 s) in MKV.
  await ffmpeg(
    '-f', 'lavfi', '-i', 'testsrc2=s=160x90:r=25:d=5',
    '-f', 'lavfi', '-i', `aevalsrc='${burstExpr}':s=48000:d=5`,
    '-af', "aselect='not(between(t,1.5,2.5))'",
    '-c:v', 'libx264', '-pix_fmt', 'yuv420p', '-g', '25', '-c:a', 'aac', '-b:a', '128k',
    join(dir, 'mid_gap.mkv'),
  );
  // 3) MPEG-TS with non-zero start time (~10 s) and audio delayed +0.5 s.
  await ffmpeg(
    '-f', 'lavfi', '-i', 'testsrc2=s=160x90:r=25:d=4',
    '-itsoffset', '0.5', '-f', 'lavfi', '-i', `aevalsrc='${burstExpr}':s=48000:d=3.5`,
    '-c:v', 'libx264', '-pix_fmt', 'yuv420p', '-g', '25', '-c:a', 'aac', '-b:a', '128k',
    '-output_ts_offset', '10', '-f', 'mpegts',
    join(dir, 'nonzero.ts'),
  );
  // 4) Audio starts 0.5 s before video.
  await ffmpeg(
    '-itsoffset', '0.5', '-f', 'lavfi', '-i', 'testsrc2=s=160x90:r=25:d=3.5',
    '-f', 'lavfi', '-i', `aevalsrc='${burstExpr}':s=48000:d=4`,
    '-c:v', 'libx264', '-pix_fmt', 'yuv420p', '-g', '25', '-c:a', 'aac', '-b:a', '128k',
    join(dir, 'early_audio.mp4'),
  );

  server = await serve(0, { '/media/': `${dir}/` });
  chrome = await launch({ args: ['--disable-gpu'] });
  page = await chrome.page(`http://localhost:${server.address().port}/test/engine.html`);
  await page.until(() => window.ready);
});

after(async () => {
  await chrome?.close();
  server?.close();
  if (dir) await rm(dir, { recursive: true, force: true });
});

test('RNNoise v0.1.1 denoise: lazy load, loudness({ denoise }), stream-copy export, and transcode export', async () => {
  const res = await page.run(async () => {
    const fetchBlob = async (name) => (await fetch(`/media/${name}`)).blob();
    const noisy = await engine.open(await fetchBlob('noisy.mp4'));
    const silent = await engine.open(await fetchBlob('silent.mp4'));
    const music = await engine.open(await fetchBlob('music.m4a'));
    try {
      // Silent file returns null for denoise and loudness({ denoise: true }).
      const silentDenoised = await silent.denoise();
      const silentLoud = await silent.loudness({ denoise: true });

      // Reel refuses denoise() directly.
      const reel = engine.join({ 1: noisy });
      let reelErr = null;
      try {
        reel.denoise();
      } catch (e) {
        reelErr = e.message;
      }
      await reel.close();

      // Raw loudness vs denoised loudness (and cache hit).
      const rawLufs = await noisy.loudness();
      let progressSeen = 0;
      const wavBlob = await noisy.denoise({ onProgress: () => { progressSeen++; } });
      const t0 = performance.now();
      const denLufs1 = await noisy.loudness({ denoise: true });
      const t1 = performance.now();
      const denLufs2 = await noisy.loudness({ denoise: true });
      const t2 = performance.now();

      // Plan with denoise: true keeps video stream-copyable while re-encoding audio.
      const plan = await noisy.plan({ denoise: true });

      // Export with denoise: true (stream-copy video + denoised audio) and copy: 'never' (full transcode + volume 1.5).
      const copyExp = await noisy.export({ denoise: true });
      const copyBytes = Array.from(new Uint8Array(await copyExp.file.arrayBuffer()));
      await copyExp.release();

      const transExp = await noisy.export({ denoise: true, volume: 1.5 }, { copy: 'never' });
      const transSize = transExp.bytes;
      await transExp.release();

      // Denoise + duck + playback starting mid-speech (2.5 s) exercises warmDuck over denoisedBlob.
      const duckSounds = [{ media: music, duck: true }];
      const duckExp = await noisy.export({ denoise: true }, { copy: 'never', sounds: duckSounds });
      const duckExpSize = duckExp.bytes;
      await duckExp.release();
      const playState = await new Promise((resolve, reject) => {
        let playback;
        const timer = setTimeout(() => {
          playback?.stop();
          reject(new Error('playback warmDuck timed out'));
        }, 10_000);
        playback = noisy.play({ denoise: true }, {
          fromUs: 2_500_000,
          sounds: duckSounds,
          onPicture: (p) => p.close(),
          onState: (state) => {
            if (state === 'playing' || state === 'ended') {
              clearTimeout(timer);
              playback.stop();
              resolve(state);
            }
          },
        });
        playback.done.catch((err) => {
          clearTimeout(timer);
          reject(err);
        });
      });

      return {
        silentDenoised,
        silentLoud,
        reelErr,
        rawLufs,
        wavSize: wavBlob?.size ?? 0,
        progressSeen,
        denLufs1,
        denLufs2,
        cachedMs: t2 - t1,
        firstLufsMs: t1 - t0,
        planCopy: plan.copy,
        exportedCopied: copyExp.copied,
        exportedSound: copyExp.sound,
        copyBytes,
        transSize,
        duckExpSize,
        playState,
      };
    } finally {
      await noisy.close();
      await silent.close();
      await music.close();
    }
  });

  assert.equal(res.silentDenoised, null);
  assert.equal(res.silentLoud, null);
  assert.equal(res.reelErr, 'Ask each file for its own.');
  assert.ok(res.wavSize > 44, `expected WAV blob > 44 bytes, got ${res.wavSize}`);
  assert.ok(res.progressSeen >= 1, 'expected denoise progress callback');
  assert.ok(typeof res.rawLufs === 'number' && typeof res.denLufs1 === 'number');
  assert.equal(res.denLufs1, res.denLufs2);
  assert.ok(res.denLufs1 < res.rawLufs, `denoised loudness (${res.denLufs1}) should be lower than noisy (${res.rawLufs})`);
  assert.ok(res.rawLufs - res.denLufs1 < 3, `speech loudness should be preserved (${res.rawLufs} -> ${res.denLufs1})`);
  assert.equal(res.planCopy.possible, true);
  assert.equal(res.planCopy.sound, 'encode');
  assert.equal(res.exportedCopied, true);
  assert.equal(res.exportedSound, 'encode');
  assert.ok(res.transSize > 1000);
  assert.ok(res.duckExpSize > 1000);
  assert.ok(res.playState === 'playing' || res.playState === 'ended', `unexpected playState=${res.playState}`);

  // Write exported MP4 and compare noise floor (including leading 0.0..0.5 s reverse-warmup!) vs original noisy.mp4.
  const outPath = join(dir, 'denoised_copy.mp4');
  await writeFile(outPath, Buffer.from(res.copyBytes));
  const rawHeadDb = await rmsDb(join(dir, 'noisy.mp4'), 0.0, 0.5);
  const denHeadDb = await rmsDb(outPath, 0.0, 0.5);
  const rawNoiseDb = await rmsDb(join(dir, 'noisy.mp4'), 0.2, 1.6);
  const denNoiseDb = await rmsDb(outPath, 0.2, 1.6);
  const rawSigDb = await rmsDb(join(dir, 'noisy.mp4'), 2.2, 1.6);
  const denSigDb = await rmsDb(outPath, 2.2, 1.6);
  assert.ok(rawHeadDb - denHeadDb >= 15, `expected >= 15 dB leading 0..0.5 s noise drop (reverse warmup), got raw=${rawHeadDb.toFixed(1)} den=${denHeadDb.toFixed(1)} dBFS`);
  assert.ok(rawNoiseDb - denNoiseDb >= 15, `expected >= 15 dB noise drop, got raw=${rawNoiseDb.toFixed(1)} den=${denNoiseDb.toFixed(1)} dBFS`);
  assert.ok(Math.abs(rawSigDb - denSigDb) < 6, `expected signal preserved within 6 dB, got raw=${rawSigDb.toFixed(1)} den=${denSigDb.toFixed(1)} dBFS`);
});

test('RNNoise denoise preserves A/V timeline sync (<= 1 ms) across late audio, mid-gap, non-zero TS, and early audio', async () => {
  const cases = [
    { name: 'late_audio.mp4', fromUs: 1_000_000 },
    { name: 'late_audio.mkv', fromUs: 1_000_000 },
    { name: 'mid_gap.mkv', fromUs: 2_000_000 },
    { name: 'nonzero.ts', fromUs: 1_000_000 },
    { name: 'early_audio.mp4', fromUs: 1_000_000 },
  ];

  for (const { name, fromUs } of cases) {
    const res = await page.run(async ({ name, fromUs }) => {
      const blob = await (await fetch(`/media/${name}`)).blob();
      const media = await engine.open(blob);

      const capturePlay = async (edit) => {
        const chunks = [];
        let total = 0;
        const targetSamples = 96000; // 2.0 s from fromUs
        const origCopy = AudioBuffer.prototype.copyToChannel;
        AudioBuffer.prototype.copyToChannel = function (source, channelNumber, ...rest) {
          if (channelNumber === 0) {
            chunks.push(new Float32Array(source));
            total += source.length;
          }
          return origCopy.call(this, source, channelNumber, ...rest);
        };
        try {
          await new Promise((resolve, reject) => {
            let pb;
            const check = setInterval(() => {
              if (total >= targetSamples) {
                clearInterval(check);
                clearTimeout(timer);
                pb.stop();
                resolve();
              }
            }, 20);
            const timer = setTimeout(() => {
              clearInterval(check);
              pb?.stop();
              resolve();
            }, 6000);
            pb = media.play(edit, {
              fromUs,
              onPicture: (p) => p.close(),
              onState: (st) => {
                if (st === 'ended') {
                  clearInterval(check);
                  clearTimeout(timer);
                  resolve();
                }
              },
            });
            pb.done.catch((err) => {
              clearInterval(check);
              clearTimeout(timer);
              reject(err);
            });
          });
        } finally {
          AudioBuffer.prototype.copyToChannel = origCopy;
        }
        const out = new Float32Array(total);
        let off = 0;
        for (const c of chunks) {
          out.set(c, off);
          off += c.length;
        }
        // Return downsampled-by-1? No, 48 kHz for 2s is only 96k floats (~384 KB); encode as base64 Int16 to cross CDP fast.
        const i16 = new Int16Array(out.length);
        for (let i = 0; i < out.length; i++) {
          const v = Math.round(out[i] * 32767);
          i16[i] = v < -32768 ? -32768 : v > 32767 ? 32767 : v;
        }
        const u8 = new Uint8Array(i16.buffer);
        let bin = '';
        for (let i = 0; i < u8.length; i += 8192) bin += String.fromCharCode(...u8.subarray(i, i + 8192));
        return btoa(bin);
      };

      const exportB64 = async (edit, opts = {}) => {
        const exp = await media.export(edit, opts);
        const u8 = new Uint8Array(await exp.file.arrayBuffer());
        await exp.release();
        let bin = '';
        for (let i = 0; i < u8.length; i += 8192) bin += String.fromCharCode(...u8.subarray(i, i + 8192));
        return { b64: btoa(bin), copied: exp.copied };
      };

      try {
        const playRefB64 = await capturePlay({ denoise: false });
        const playDenB64 = await capturePlay({ denoise: true });
        const copyRef = await exportB64({ denoise: false });
        const copyDen = await exportB64({ denoise: true });
        const reencRef = await exportB64({ denoise: false }, { copy: 'never' });
        const reencDen = await exportB64({ denoise: true }, { copy: 'never' });
        return { playRefB64, playDenB64, copyRef, copyDen, reencRef, reencDen };
      } finally {
        await media.close();
      }
    }, { name, fromUs });

    const decodeI16 = (b64) => {
      const buf = Buffer.from(b64, 'base64');
      const i16 = new Int16Array(buf.buffer, buf.byteOffset, buf.byteLength >> 1);
      const f32 = new Float32Array(i16.length);
      for (let i = 0; i < i16.length; i++) f32[i] = i16[i] / 32767;
      return f32;
    };

    const playRef = decodeI16(res.playRefB64);
    const playDen = decodeI16(res.playDenB64);
    const playLag = crossCorrLagMs(playRef, playDen);

    const pCopyRef = join(dir, `${name}.copy.ref.mp4`);
    const pCopyDen = join(dir, `${name}.copy.den.mp4`);
    const pReencRef = join(dir, `${name}.reenc.ref.mp4`);
    const pReencDen = join(dir, `${name}.reenc.den.mp4`);
    await writeFile(pCopyRef, Buffer.from(res.copyRef.b64, 'base64'));
    await writeFile(pCopyDen, Buffer.from(res.copyDen.b64, 'base64'));
    await writeFile(pReencRef, Buffer.from(res.reencRef.b64, 'base64'));
    await writeFile(pReencDen, Buffer.from(res.reencDen.b64, 'base64'));

    const copyLag = crossCorrLagMs(await readPcm48k(pCopyRef), await readPcm48k(pCopyDen));
    const reencLag = crossCorrLagMs(await readPcm48k(pReencRef), await readPcm48k(pReencDen));

    assert.ok(
      Math.abs(playLag.lagMs) <= 1.0 && playLag.corr > 0.5,
      `${name} play(fromUs=${fromUs}): lag=${playLag.lagMs.toFixed(2)} ms, corr=${playLag.corr.toFixed(3)}`,
    );
    assert.ok(
      Math.abs(copyLag.lagMs) <= 1.0 && copyLag.corr > 0.5,
      `${name} export(copy): lag=${copyLag.lagMs.toFixed(2)} ms, corr=${copyLag.corr.toFixed(3)}`,
    );
    assert.ok(
      Math.abs(reencLag.lagMs) <= 1.0 && reencLag.corr > 0.5,
      `${name} export(reencode): lag=${reencLag.lagMs.toFixed(2)} ms, corr=${reencLag.corr.toFixed(3)}`,
    );
  }
});

test('Reel.ensureDenoised runs sequentially with total progress, sounds[].denoise denoises PiP, and cancel reports cancelled', async () => {
  const res = await page.run(async () => {
    const fetchBlob = async (name) => (await fetch(`/media/${name}`)).blob();
    const m1 = await engine.open(await fetchBlob('noisy.mp4'));
    const m2 = await engine.open(await fetchBlob('noisy.mp4'));
    const silent = await engine.open(await fetchBlob('silent.mp4'));
    const pip = await engine.open(await fetchBlob('noisy.mp4'));
    const cancelTarget = await engine.open(await fetchBlob('noisy.mp4'));
    try {
      // 1) Reel.ensureDenoised runs sequentially (maxConcurrent === 1) and reports overall progress 0..1.
      const reel = engine.join({ 1: m1, 2: m2 });
      let inFlight = 0;
      let maxConcurrent = 0;
      for (const m of [m1, m2]) {
        const orig = m.denoise.bind(m);
        m.denoise = async (opts) => {
          inFlight++;
          if (inFlight > maxConcurrent) maxConcurrent = inFlight;
          try {
            return await orig(opts);
          } finally {
            inFlight--;
          }
        };
      }
      const progress = [];
      const all = reel.completed({
        denoise: true,
        parts: [
          { file: 1, startUs: 0, endUs: m1.durationUs },
          { file: 2, startUs: 0, endUs: m2.durationUs },
        ],
      });
      await reel.ensureDenoised(all, { onProgress: (p) => progress.push(p) });
      await reel.close();

      // 2) sounds[].denoise: true denoises a PiP sound track overlaid on a silent video (auto-denoising if not yet denoised).
      const pipExp = await silent.export({}, {
        copy: 'never',
        sounds: [{ media: pip, startUs: 0, endUs: silent.durationUs, atUs: 0, denoise: true }],
      });
      const pipBytes = Array.from(new Uint8Array(await pipExp.file.arrayBuffer()));
      await pipExp.release();

      // 3) Aborting denoise mid-flight reports reason === 'cancelled' (never 'failed').
      const ac = new AbortController();
      let cancelReason = null;
      try {
        await cancelTarget.denoise({
          signal: ac.signal,
          onProgress: () => ac.abort(),
        });
      } catch (err) {
        cancelReason = err.reason ?? err.name;
      }
      // If the short 4 s clip finished before onProgress fired, also test immediate abort during worker execution.
      if (cancelReason === null) {
        const m3 = await engine.open(await fetchBlob('noisy.mp4'));
        const ac2 = new AbortController();
        setTimeout(() => ac2.abort(), 5);
        try {
          await m3.denoise({ signal: ac2.signal });
        } catch (err) {
          cancelReason = err.reason ?? err.name;
        }
        await m3.close();
      }

      return { maxConcurrent, progress, pipBytes, cancelReason };
    } finally {
      await m1.close();
      await m2.close();
      await silent.close();
      await pip.close();
      await cancelTarget.close();
    }
  });

  assert.equal(res.maxConcurrent, 1, `expected sequential Reel denoise (maxConcurrent=1), got ${res.maxConcurrent}`);
  assert.ok(res.progress.length >= 2, `expected multiple progress callbacks, got ${res.progress.length}`);
  assert.equal(res.progress[res.progress.length - 1], 1);
  for (let i = 1; i < res.progress.length; i++) {
    assert.ok(res.progress[i] >= res.progress[i - 1] - 1e-9, `expected monotonic progress: ${res.progress}`);
  }
  assert.equal(res.cancelReason, 'cancelled', `expected cancelReason='cancelled', got ${res.cancelReason}`);

  // Verify PiP sound track was actually denoised (>= 15 dB pink noise drop in 0.2..0.9 s).
  const pipOut = join(dir, 'pip_denoised.mp4');
  await writeFile(pipOut, Buffer.from(res.pipBytes));
  const rawDb = await rmsDb(join(dir, 'noisy.mp4'), 0.2, 0.7);
  const denDb = await rmsDb(pipOut, 0.2, 0.7);
  assert.ok(rawDb - denDb >= 15, `expected >= 15 dB PiP noise drop via sounds[].denoise, got raw=${rawDb.toFixed(1)} den=${denDb.toFixed(1)} dBFS`);
});

test('Joined reels (with silent middle clip), canvas edit, concurrent cancel, close-during-denoise, and no-limiter loudness', async () => {
  // Generate a loud 0 dBFS voiced clip (~-9 dBFS RMS) to verify denoise-only export does not squash peaks to -3 dBFS.
  const loudPath = join(dir, 'loud_voice.mp4');
  await ffmpeg(
    '-f', 'lavfi', '-i', 'testsrc2=s=160x90:r=25:d=3',
    '-f', 'lavfi', '-i', "aevalsrc='0.95*sin(2*PI*220*t)|0.95*sin(2*PI*220*t)':s=48000:d=3",
    '-c:v', 'libx264', '-pix_fmt', 'yuv420p', '-g', '25', '-c:a', 'aac', '-b:a', '128k',
    loudPath,
  );

  const res = await page.run(async () => {
    const fetchBlob = async (name) => (await fetch(`/media/${name}`)).blob();
    const m1 = await engine.open(await fetchBlob('noisy.mp4'));
    const m2 = await engine.open(await fetchBlob('noisy.mp4'));
    const silent = await engine.open(await fetchBlob('silent.mp4'));
    const loud = await engine.open(await fetchBlob('loud_voice.mp4'));

    const playOk = (target, edit) => new Promise((resolve, reject) => {
      let pb;
      const timer = setTimeout(() => { pb?.stop(); reject(new Error('play timed out')); }, 10_000);
      pb = target.play(edit, {
        onPicture: (p) => p.close(),
        onState: (st) => {
          if (st === 'playing' || st === 'ended') {
            clearTimeout(timer);
            pb.stop();
            resolve(st);
          }
        },
      });
      pb.done.catch((err) => { clearTimeout(timer); reject(err); });
    });

    try {
      // 1) Two-file joined reel: play, copy export, re-encode export.
      const reel2 = engine.join({ 1: m1, 2: m2 });
      const edit2 = {
        denoise: true,
        parts: [
          { file: 1, startUs: 0, endUs: 1_500_000 },
          { file: 2, startUs: 2_000_000, endUs: 3_500_000 },
        ],
      };
      const r2Play = await playOk(reel2, edit2);
      const r2Copy = await reel2.export(edit2);
      const r2CopyBytes = r2Copy.bytes;
      await r2Copy.release();
      const r2Reenc = await reel2.export(edit2, { copy: 'never' });
      const r2ReencBytes = r2Reenc.bytes;
      await r2Reenc.release();
      await reel2.close();

      // 2) Joined reel with a silent clip in the middle: play, copy export, re-encode export.
      const reelMidSilent = engine.join({ 1: m1, 2: silent, 3: m2 });
      const editMid = {
        denoise: true,
        parts: [
          { file: 1, startUs: 0, endUs: 1_000_000 },
          { file: 2, startUs: 0, endUs: silent.durationUs },
          { file: 3, startUs: 2_000_000, endUs: 3_000_000 },
        ],
      };
      const rMidPlay = await playOk(reelMidSilent, editMid);
      const rMidCopy = await reelMidSilent.export(editMid);
      const rMidCopyBytes = rMidCopy.bytes;
      await rMidCopy.release();
      const rMidReenc = await reelMidSilent.export(editMid, { copy: 'never' });
      const rMidReencBytes = rMidReenc.bytes;
      await rMidReenc.release();
      await reelMidSilent.close();

      // 3) Single file with edit.canvas: play, copy export, re-encode export.
      const editCanvas = { denoise: true, canvas: { width: 320, height: 180, fps: 25 } };
      const cPlay = await playOk(m1, editCanvas);
      const cCopy = await m1.export(editCanvas);
      const cCopyBytes = cCopy.bytes;
      await cCopy.release();
      const cReenc = await m1.export(editCanvas, { copy: 'never' });
      const cReencBytes = cReenc.bytes;
      await cReenc.release();

      // 4) Concurrent callers: first cancels, remaining share one denoise job and receive progress.
      const conc = await engine.open(await fetchBlob('noisy.mp4'));
      const ac1 = new AbortController();
      let secondProgress = 0;
      const p1 = conc.denoise({ signal: ac1.signal }).catch((e) => e.reason ?? e.name);
      const p2 = conc.denoise({ onProgress: () => { secondProgress++; } });
      const p3 = conc.loudness({ denoise: true });
      ac1.abort();
      const [r1, r2, r3] = await Promise.all([p1, p2, p3]);
      await conc.close();

      // 5) Closing media mid-denoise rejects waiter with reason === 'closed'.
      const closer = await engine.open(await fetchBlob('noisy.mp4'));
      const closeWait = closer.denoise().catch((e) => e.reason ?? e.name);
      await closer.close();
      const closeReason = await closeWait;

      // 5b) Aborting the only denoise waiter and immediately calling denoise()/loudness() on the next tick must succeed.
      const restartMedia = await engine.open(await fetchBlob('noisy.mp4'));
      const acRestart = new AbortController();
      const firstCancel = restartMedia.denoise({ signal: acRestart.signal }).catch((e) => e.reason ?? e.name);
      acRestart.abort();
      const restartBlob = await restartMedia.denoise();
      const firstCancelReason = await firstCancel;
      await restartMedia.close();

      const restartLoudMedia = await engine.open(await fetchBlob('noisy.mp4'));
      const acLoud = new AbortController();
      const firstLoudCancel = restartLoudMedia.loudness({ denoise: true, signal: acLoud.signal }).catch((e) => e.reason ?? e.name);
      acLoud.abort();
      const restartLoudVal = await restartLoudMedia.loudness({ denoise: true });
      const firstLoudReason = await firstLoudCancel;
      await restartLoudMedia.close();

      // 6) Loud 0 dBFS clip with denoise: true alone (no sounds, volume 1) is not squashed by -3 dB limiter.
      const loudWav = await loud.denoise();
      const loudWavBytes = Array.from(new Uint8Array(await loudWav.arrayBuffer()));
      const loudExp = await loud.export({ denoise: true }, { copy: 'never' });
      const loudExpBytes = Array.from(new Uint8Array(await loudExp.file.arrayBuffer()));
      await loudExp.release();

      return {
        r2Play, r2CopyBytes, r2ReencBytes,
        rMidPlay, rMidCopyBytes, rMidReencBytes,
        cPlay, cCopyBytes, cReencBytes,
        r1, r2Size: r2?.size ?? 0, r3, secondProgress,
        closeReason,
        firstCancelReason, restartBlobSize: restartBlob?.size ?? 0,
        firstLoudReason, restartLoudVal,
        loudWavBytes, loudExpBytes,
      };
    } finally {
      await m1.close();
      await m2.close();
      await silent.close();
      await loud.close();
    }
  });

  assert.ok(res.r2Play === 'playing' || res.r2Play === 'ended');
  assert.ok(res.r2CopyBytes > 1000 && res.r2ReencBytes > 1000);
  assert.ok(res.rMidPlay === 'playing' || res.rMidPlay === 'ended');
  assert.ok(res.rMidCopyBytes > 1000 && res.rMidReencBytes > 1000);
  assert.ok(res.cPlay === 'playing' || res.cPlay === 'ended');
  assert.ok(res.cCopyBytes > 1000 && res.cReencBytes > 1000);
  assert.equal(res.r1, 'cancelled');
  assert.ok(res.r2Size > 44);
  assert.equal(typeof res.r3, 'number');
  assert.ok(res.secondProgress >= 1, `expected second concurrent caller to receive progress, got ${res.secondProgress}`);
  assert.equal(res.closeReason, 'closed', `expected closeReason='closed', got ${res.closeReason}`);
  assert.equal(res.firstCancelReason, 'cancelled');
  assert.ok(res.restartBlobSize > 1000, `immediate denoise after abort should succeed, got ${res.restartBlobSize}`);
  assert.equal(res.firstLoudReason, 'cancelled');
  assert.ok(typeof res.restartLoudVal === 'number' && Number.isFinite(res.restartLoudVal), `immediate loudness after abort should succeed, got ${res.restartLoudVal}`);

  // Verify loud 0 dBFS clip exported with denoise: true alone preserves loudness within 0.5 dB of denoised WAV.
  const loudWavPath = join(dir, 'loud_den.wav');
  const loudExpPath = join(dir, 'loud_den.mp4');
  await writeFile(loudWavPath, Buffer.from(res.loudWavBytes));
  await writeFile(loudExpPath, Buffer.from(res.loudExpBytes));
  const wavDb = await rmsDb(loudWavPath, 0.5, 2.0);
  const expDb = await rmsDb(loudExpPath, 0.5, 2.0);
  assert.ok(Math.abs(wavDb - expDb) < 0.8, `expected denoise-only export not limited by -3 dB limiter: wav=${wavDb.toFixed(2)} dBFS, exp=${expDb.toFixed(2)} dBFS`);
});

test('speech is cleaned again if the browser took away the cached WAV', async () => {
  const got = await page.run(async () => {
    const m = await engine.open(await (await fetch('/media/noisy.mp4')).blob());
    try {
      const first = await m.denoise();
      const wav = new Uint8Array(await first.arrayBuffer());
      const root = (await navigator.storageBuckets?.keys())?.includes('pion-ffmpeg')
        ? await (await navigator.storageBuckets.open('pion-ffmpeg')).getDirectory()
        : await navigator.storage.getDirectory();
      const equal = async (file) => {
        const bytes = new Uint8Array(await file.arrayBuffer());
        return bytes.length === wav.length && bytes.every((v, i) => v === wav[i]);
      };
      const checks = [];
      const cached = await m.denoise({ onProgress: (p) => checks.push(p) });
      await root.removeEntry(first.name);
      // The two callers share the new job, including its check of the old file.
      const [second, shared] = await Promise.all([m.denoise(), m.denoise()]);
      const same = await equal(second);
      await root.removeEntry(second.name);
      const out = await m.export({ denoise: true });
      const bytes = (await out.file.arrayBuffer()).byteLength;
      await out.release();
      const files = (await storedNames()).filter((name) => name.endsWith('.wav'));
      const third = await m.denoise();
      return {
        cached: first.name === cached.name && checks.at(-1) === 1,
        rebuilt: second.name !== first.name && shared === second && same,
        exported: bytes > 0 && files.length === 1 && files[0] === third.name && third.name !== second.name && await equal(third),
      };
    } finally {
      await m.close();
    }
  });
  assert.deepEqual(got, { cached: true, rebuilt: true, exported: true });
});

test('denoise-worker.js 404 falls back in-thread, close mid-export finishes byte-identically, and progress ticks sub-30s', async () => {
  // 1) Closing media mid-export must NOT delete the OPFS denoised WAV until export finishes, and OPFS must be empty after.
  const midClose = await page.run(async () => {
    const blob = await (await fetch('/media/noisy.mp4')).blob();
    const refM = await engine.open(blob);
    const refExp = await refM.export({ denoise: true }, { copy: 'never' });
    const refBytes = Array.from(new Uint8Array(await refExp.file.arrayBuffer()));
    await refExp.release();
    await refM.close();

    const m = await engine.open(blob);
    const ticks = [];
    await m.denoise({ onProgress: (p) => ticks.push(p) });
    let closedMid = false;
    const exp = await m.export({ denoise: true }, {
      copy: 'never',
      onProgress: ({ progress }) => {
        if (!closedMid && progress >= 0.05) {
          closedMid = true;
          m.close().catch(() => {});
        }
      },
    });
    const expBytes = Array.from(new Uint8Array(await exp.file.arrayBuffer()));
    await exp.release();
    if (!closedMid) await m.close();
    // Wait briefly for async letGo() cleanup and inspect OPFS root.
    await new Promise((r) => setTimeout(r, 150));
    const leftover = (await storedNames()).filter((k) => k.startsWith('pion-ffmpeg-export-'));
    return {
      closedMid,
      sameLen: refBytes.length === expBytes.length,
      sameBytes: refBytes.length === expBytes.length && refBytes.every((b, i) => b === expBytes[i]),
      ticks,
      leftover,
    };
  });
  assert.equal(midClose.sameLen, true, 'mid-export close must produce same byte length');
  assert.equal(midClose.sameBytes, true, 'mid-export close must produce byte-identical MP4');
  assert.deepEqual(midClose.leftover, [], `OPFS must be empty after export+close, found: ${midClose.leftover}`);
  const midTicks = midClose.ticks.filter((p) => p > 0 && p < 1);
  assert.ok(midTicks.length >= 2, `expected fine-grained progress callbacks on 4 s clip, got ${JSON.stringify(midClose.ticks)}`);

  // 1b) Uncached export({ denoise: true }, { onProgress }) reports monotonic progress including the denoise phase (<= 0.25).
  const expProg = await page.run(async () => {
    const blob = await (await fetch('/media/noisy.mp4')).blob();
    const m = await engine.open(blob);
    const ticks = [];
    const exp = await m.export({ denoise: true }, { onProgress: (info) => ticks.push(info.progress) });
    await exp.release();
    await m.close();
    return ticks;
  });
  assert.ok(expProg.some((p) => p > 0 && p <= 0.25), `expected denoise-phase progress <= 0.25, got ${JSON.stringify(expProg)}`);
  for (let i = 1; i < expProg.length; i++) {
    assert.ok(expProg[i] >= expProg[i - 1], `export progress must not regress: ${JSON.stringify(expProg)}`);
  }

  // 2) denoise-worker.js 404 falls back to in-thread RNNoise cleanly.
  const upstreamBase = `http://127.0.0.1:${server.address().port}`;
  const proxy = createServer(async (req, res) => {
    try {
      if (req.url?.includes('denoise-worker.js')) {
        res.writeHead(404, { 'content-type': 'text/plain' });
        res.end('not found');
        return;
      }
      const upstream = await fetch(`${upstreamBase}${req.url}`);
      const headers = {};
      for (const [k, v] of upstream.headers.entries()) {
        if (k.toLowerCase() !== 'content-encoding') headers[k] = v;
      }
      res.writeHead(upstream.status, headers);
      res.end(Buffer.from(await upstream.arrayBuffer()));
    } catch (e) {
      res.writeHead(500);
      res.end(String(e));
    }
  });
  await new Promise((resolve) => proxy.listen(0, '127.0.0.1', resolve));
  const port = proxy.address().port;
  const page2 = await chrome.page(`http://127.0.0.1:${port}/test/engine.html`);
  try {
    const out = await page2.run(async () => {
      const { Engine } = await import('/src/engine.js');
      const eng = new Engine();
      try {
        const blob = await (await fetch('/media/noisy.mp4')).blob();
        const media = await eng.open(blob);
        try {
          const wav = await media.denoise();
          return { size: wav.size };
        } finally {
          await media.close();
        }
      } finally {
        eng.close();
      }
    });
    assert.ok(out.size > 44, `expected valid denoised WAV via in-thread fallback, got ${out.size} bytes`);
  } finally {
    proxy.closeAllConnections?.();
    await new Promise((resolve) => proxy.close(resolve));
  }
});

test('denoiseSound passes compact to openOutput so compact mode flushes at 4 MiB instead of 16 MiB', async () => {
  // 24 s stereo @ 48 kHz 16-bit PCM WAV is ~4.6 MiB: > 4 MiB compact write buffer, < 16 MiB desktop write buffer.
  await ffmpeg(
    '-f', 'lavfi', '-i', 'sine=frequency=440:sample_rate=48000:duration=24',
    '-ac', '2', '-c:a', 'aac', '-b:a', '64k',
    join(dir, 'long24.m4a'),
  );
  const res = await page.run(async () => {
    const blob = await (await fetch('/media/long24.m4a')).blob();
    const runOne = async (compact) => {
      const Real = Worker;
      const eng = new Engine();
      eng.compact = compact;
      window.Worker = class extends Real {
        constructor(url, options) {
          super(String(url).replace('/src/worker.js', '/test/worker.js'), options);
        }
      };
      eng.screen.start();
      window.Worker = Real;
      const askCounts = () => new Promise((resolve) => {
        const onMsg = ({ data }) => {
          if (data.fault === 'counts') {
            eng.screen.worker.removeEventListener('message', onMsg);
            resolve(data);
          }
        };
        eng.screen.worker.addEventListener('message', onMsg);
        eng.screen.worker.postMessage({ fault: 'counts' });
      });
      try {
        const media = await eng.open(blob);
        try {
          const wav = await media.denoise();
          const counts = await askCounts();
          return { size: wav.size, syncWrites: counts.syncWrites };
        } finally {
          await media.close();
        }
      } finally {
        eng.close();
      }
    };
    return { desktop: await runOne(false), compact: await runOne(true) };
  });
  assert.ok(res.desktop.size > 4 * 1024 * 1024 && res.desktop.size < 16 * 1024 * 1024, `expected 4..16 MiB WAV, got ${res.desktop.size}`);
  assert.equal(res.compact.size, res.desktop.size);
  // Desktop buffers all ~4.6 MiB in 16 MiB writeBuf -> 1 flush before header rewrite + 1 on close = 2 syncWrites.
  // Compact flushes at 4 MiB mid-stream -> 1 mid-stream flush + 1 remainder flush + 1 header rewrite on close >= 3 syncWrites.
  assert.equal(res.desktop.syncWrites, 2, `expected 2 syncWrites in desktop mode (16 MiB buffer), got ${res.desktop.syncWrites}`);
  assert.ok(res.compact.syncWrites >= 3, `expected >=3 syncWrites in compact mode (4 MiB buffer), got ${res.compact.syncWrites}`);
});
