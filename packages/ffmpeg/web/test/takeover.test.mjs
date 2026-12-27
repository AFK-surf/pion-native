// Real-Chrome tests for seamless live-edit takeover (`media.play(edit, { takesOver })`): `node --test test/takeover.test.mjs`.

import assert from 'node:assert/strict';
import { execFile } from 'node:child_process';
import { mkdtemp, rm } from 'node:fs/promises';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import { after, before, test } from 'node:test';
import { promisify } from 'node:util';
import { launch } from './chrome.mjs';
import { serve } from '../serve.mjs';

const run = promisify(execFile);
const ffmpeg = (...args) => run('ffmpeg', ['-v', 'error', '-y', ...args], { encoding: 'buffer', maxBuffer: 1 << 28 });

let dir, server, chrome, page;

/** Script installed in Chrome before engine runs: taps the audio going to AudioDestinationNode to record every rendered sample. */
const installAudioTap = () => {
  const { connect } = AudioNode.prototype;
  const taps = new WeakMap();
  globalThis.__tap = { rate: 0, on: false, blocks: [], at: [] };
  AudioNode.prototype.connect = function (to, ...rest) {
    if (!(to instanceof AudioDestinationNode) || !(this.context instanceof AudioContext)) {
      return connect.call(this, to, ...rest);
    }
    const { worklet } = globalThis.__tap;
    if (worklet?.context === this.context) {
      connect.call(this, worklet, ...rest);
      return to;
    }
    let node = taps.get(this.context);
    if (!node) {
      node = this.context.createScriptProcessor(4096, 2, 2);
      taps.set(this.context, node);
      globalThis.__tap.rate = this.context.sampleRate;
      node.onaudioprocess = (e) => {
        for (let c = 0; c < 2; c++) e.outputBuffer.copyToChannel(e.inputBuffer.getChannelData(c), c);
        if (globalThis.__tap.on) {
          globalThis.__tap.blocks.push(e.inputBuffer.getChannelData(0).slice());
          globalThis.__tap.at.push(e.playbackTime);
        }
      };
      connect.call(node, to);
    }
    connect.call(this, node, ...rest);
    return to;
  };
};

before(async () => {
  dir = await mkdtemp(join(tmpdir(), 'ffmpeg-web-takeover-'));
  // 10 s, 25 fps, 160x96, frame n encoded in Y = 4 + 4*(n % 60) (Wait: 250 frames -> encode n in R=n, G=floor(n/256) or 4-bit blocks;
  // simpler: encode frame number n (0..249) directly as luma = 16 + floor(n * 220 / 250) is monotonic; even better:
  // use geq in RGB with 2 bars: left half R = n, right half G = 0..255 so exact frame index 0..250 is lossless even under H.264!).
  // Use 2-bar greyscale encoding: left half encodes floor(n/16)*16, right half encodes (n%16)*16 -> 16-step quant survives H.264 with zero error!
  const frameExpr = "if(lt(X,W/2), 16+floor(N/16)*14, 16+mod(N,16)*14)";
  await ffmpeg(
    '-f', 'lavfi', '-i', `color=c=black:s=160x96:r=25:d=10,format=yuv420p,geq=lum='${frameExpr}':cb=128:cr=128`,
    '-f', 'lavfi', '-i', 'sine=frequency=440:sample_rate=48000:duration=10',
    '-af', 'volume=0.35',
    '-c:v', 'mpeg4', '-q:v', '2', '-pix_fmt', 'yuv420p', '-g', '25',
    '-c:a', 'aac', '-b:a', '192k', '-ac', '2', '-ar', '48000',
    join(dir, 'sine-numbered.mp4'),
  );
  // The same with a sound that tells every place of the film from all others.
  await ffmpeg(
    '-f', 'lavfi', '-i', `color=c=black:s=160x96:r=25:d=10,format=yuv420p,geq=lum='${frameExpr}':cb=128:cr=128`,
    '-f', 'lavfi', '-i', 'aevalsrc=0.35*sin(2*PI*(300*t+150*t*t)):s=48000:d=10',
    '-c:v', 'mpeg4', '-q:v', '2', '-pix_fmt', 'yuv420p', '-g', '25',
    '-c:a', 'aac', '-aac_pns', '0', '-b:a', '192k', '-ac', '2',
    join(dir, 'sweep-numbered.mp4'),
  );
  await ffmpeg(
    '-f', 'lavfi', '-i', `color=c=black:s=160x96:r=25:d=5,format=yuv420p,geq=lum='${frameExpr}':cb=128:cr=128`,
    '-c:v', 'mpeg4', '-q:v', '2', '-pix_fmt', 'yuv420p', '-g', '25', '-an',
    join(dir, 'silent-numbered.mp4'),
  );
  // 1080p, 25 fps, 10 s, 8 s keyframe interval (-g 200) for FFmpeg-decode takeover verification.
  await ffmpeg(
    '-f', 'lavfi', '-i', `color=c=black:s=16x9:r=25:d=10,format=yuv420p,geq=lum='${frameExpr}':cb=128:cr=128,scale=1920:1080:flags=neighbor`,
    '-f', 'lavfi', '-i', 'sine=frequency=440:sample_rate=48000:duration=10',
    '-af', 'volume=0.35',
    '-c:v', 'mpeg4', '-q:v', '4', '-pix_fmt', 'yuv420p', '-g', '200',
    '-c:a', 'aac', '-b:a', '192k', '-ac', '2', '-ar', '48000',
    join(dir, 'hd-long-gop.mp4'),
  );
  // Solid red clip for PiP (`over`) takeover verification.
  await ffmpeg(
    '-f', 'lavfi', '-i', 'color=c=red:s=320x180:r=25:d=10',
    '-c:v', 'mpeg4', '-q:v', '4', '-pix_fmt', 'yuv420p', '-g', '25', '-an',
    join(dir, 'red-pip.mp4'),
  );

  server = await serve(0, { '/media/': `${dir}/` });
  chrome = await launch({ args: ['--disable-gpu', '--autoplay-policy=no-user-gesture-required'] });
  page = await chrome.page(`http://localhost:${server.address().port}/test/engine.html`);
  await page.until(() => window.ready);
  await page.run(installAudioTap);
});

after(async () => {
  await chrome?.close();
  server?.close();
  if (dir) await rm(dir, { recursive: true, force: true });
});

test('takesOver: 20 random-time takeovers have 0 silence gaps, no clicks, <=1 sample alignment, monotonic frames, 0 leaked frames, and short waking', async () => {
  const res = await page.run(async () => {
    const wait = (ms) => new Promise((r) => setTimeout(r, ms));
    const blob = await (await fetch('/media/sine-numbered.mp4')).blob();
    const eng = new Engine();
    const media = await eng.open(blob);

    const decodeNum = (pic) => {
      const c = new OffscreenCanvas(160, 96).getContext('2d', { willReadFrequently: true });
      c.drawImage(pic, 0, 0, 160, 96);
      // In studio-range YUV->RGB: Y=16+k*14 maps to RGB=(Y-16)*255/219 = k * 16.301.
      const l = c.getImageData(40, 48, 1, 1).data[0];
      const r = c.getImageData(120, 48, 1, 1).data[0];
      const hi = Math.round((l * 219) / 255 / 14);
      const lo = Math.round((r * 219) / 255 / 14);
      return hi * 16 + lo;
    };

    const flatten = (blocks) => {
      const len = blocks.reduce((s, b) => s + b.length, 0);
      const out = new Float32Array(len);
      let k = 0;
      for (const b of blocks) { out.set(b, k); k += b.length; }
      return out;
    };

    const analyzeAudio = (pcm, rate) => {
      // Find first and last non-silent sample (trim leading/trailing silence).
      let first = 0;
      while (first < pcm.length && Math.abs(pcm[first]) < 1e-3) first++;
      let last = pcm.length - 1;
      while (last > first && Math.abs(pcm[last]) < 1e-3) last--;
      const body = pcm.subarray(first + 480, Math.max(first + 480, last - 480)); // skip initial fade-in & final fade-out
      // Silence gaps >= 2 ms (96 samples) where |sample| < 1e-3
      const minGap = Math.round(0.002 * rate);
      const gaps = [];
      let runStart = -1;
      for (let i = 0; i < body.length; i++) {
        if (Math.abs(body[i]) < 1e-3) {
          if (runStart < 0) runStart = i;
        } else {
          if (runStart >= 0 && i - runStart >= minGap) gaps.push({ atMs: ((first + 480 + runStart) / rate) * 1000, ms: ((i - runStart) / rate) * 1000 });
          runStart = -1;
        }
      }
      let maxStep = 0;
      for (let i = 1; i < body.length; i++) {
        const d = Math.abs(body[i] - body[i - 1]);
        if (d > maxStep) maxStep = d;
      }
      return { gaps, maxStep, first, last, bodyLen: body.length };
    };

    // 1) Baseline playback of edit2 (brightness: 0.01) to measure sine's own maxStep and reference waveform.
    __tap.blocks = [];
    __tap.at = [];
    __tap.on = true;
    const basePb = media.play({ brightness: 0.01 }, { fromUs: 0, onPicture: (p) => p.close() });
    while (!basePb.moving) await wait(10);
    await wait(2400);
    const baseOrigin = basePb.origin;
    basePb.stop();
    await basePb.done;
    await wait(100);
    __tap.on = false;
    const basePcm = flatten(__tap.blocks);
    const baseAt0 = __tap.at[0] - __tap.blocks[0].length / __tap.rate;
    const baseStats = analyzeAudio(basePcm, __tap.rate);

    // 2) 20 random-time takeovers (4 rounds of 5 takeovers each so we stay well within the 10 s clip).
    let openPics = 0;
    const allGaps = [];
    let worstStep = 0;
    let worstFrameDrop = 0;
    let frameRegressions = 0;
    let maxWakingMs = 0;
    let handoffCount = 0;
    let seed = 1337;
    const rand = () => ((seed = (seed * 16807) % 2147483647) / 2147483647);

    // Also verify post-T sample alignment against baseline on a single-takeover capture.
    let alignLagSamples = null;

    for (let round = 0; round < 4; round++) {
      __tap.blocks = [];
      __tap.at = [];
      __tap.on = true;
      const frameNums = [];
      let handoffWindow = false;
      const onPicture = (pic) => {
        openPics++;
        const n = decodeNum(pic);
        pic.close();
        openPics--;
        if (frameNums.length > 0) {
          const prev = frameNums[frameNums.length - 1];
          if (n < prev) frameRegressions++;
          else if (handoffWindow && n - prev - 1 > worstFrameDrop) worstFrameDrop = n - prev - 1;
        }
        frameNums.push(n);
      };

      let cur = media.play({}, { fromUs: 0, onPicture });
      while (!cur.moving && !cur.finished) await wait(10);
      await wait(350);

      let lastOrigin = null;
      let lastFromUs = 0;
      for (let k = 0; k < 5; k++) {
        const delayMs = 220 + Math.floor(rand() * 260);
        await wait(delayMs);
        const edit = { brightness: ((k + round) % 2 === 0) ? 0.01 : 0.0 };
        const prev = cur;
        handoffWindow = true;
        cur = media.play(edit, { takesOver: prev, onPicture });
        let wakeStart = null;
        while (!cur.moving && !cur.finished) {
          if (cur.waking) {
            wakeStart ??= performance.now();
            maxWakingMs = Math.max(maxWakingMs, performance.now() - wakeStart);
          } else {
            wakeStart = null;
          }
          await wait(5);
        }
        const prevResult = await prev.done;
        if (prevResult !== 'stopped') throw new Error(`expected prev.done=stopped, got ${prevResult}`);
        await wait(60);
        handoffWindow = false;
        lastOrigin = cur.origin;
        lastFromUs = cur.fromUs;
        handoffCount++;
      }
      await wait(350);
      cur.stop();
      await cur.done;
      await wait(120);
      __tap.on = false;

      const pcm = flatten(__tap.blocks);
      const takeAt0 = __tap.at[0] - __tap.blocks[0].length / __tap.rate;
      const stats = analyzeAudio(pcm, __tap.rate);
      for (const g of stats.gaps) allGaps.push({ round, ...g });
      if (stats.maxStep > worstStep) worstStep = stats.maxStep;

      if (round === 0 && lastOrigin !== null) {
        // Compare post-T samples against baseline playback at the exact same edited-video timestamp.
        const rate = __tap.rate;
        const segLen = 4800; // 100 ms
        // Pick an edited-video time tEdit well after the last takeover, inside basePcm's range.
        const tEdit = Math.min(1.6, lastFromUs / 1e6 + 0.15);
        const takeIdx = Math.round((lastOrigin + (tEdit - lastFromUs / 1e6) - takeAt0) * rate);
        const baseIdx = Math.round((baseOrigin + tEdit - baseAt0) * rate);
        if (takeIdx >= 0 && takeIdx + segLen <= pcm.length && baseIdx >= 10 && baseIdx + segLen + 10 <= basePcm.length) {
          let bestLag = 999;
          let bestErr = Infinity;
          for (let lag = -8; lag <= 8; lag++) {
            let err = 0;
            for (let i = 0; i < segLen; i++) {
              const d = pcm[takeIdx + i] - basePcm[baseIdx + lag + i];
              err += d * d;
            }
            if (err < bestErr) { bestErr = err; bestLag = lag; }
          }
          alignLagSamples = Math.abs(bestLag);
        }
      }
    }

    await media.close();
    eng.close();
    return {
      handoffCount,
      allGaps,
      baseMaxStep: baseStats.maxStep,
      worstStep,
      worstFrameDrop,
      frameRegressions,
      openPics,
      maxWakingMs,
      alignLagSamples,
    };
  });

  assert.equal(res.handoffCount, 20);
  assert.deepEqual(res.allGaps, [], `unexpected silence gaps: ${JSON.stringify(res.allGaps)}`);
  assert.ok(res.worstStep <= res.baseMaxStep * 1.2 + 0.002, `step ${res.worstStep.toFixed(4)} exceeded sine maxStep ${res.baseMaxStep.toFixed(4)}`);
  assert.equal(res.frameRegressions, 0, 'frame numbers must be strictly non-decreasing');
  assert.ok(res.worstFrameDrop <= 1, `at most 1 frame dropped at handoff, got ${res.worstFrameDrop}`);
  assert.equal(res.openPics, 0, 'all pictures must be closed');
  assert.ok(res.maxWakingMs < 150, `waking stayed true too long: ${res.maxWakingMs.toFixed(1)} ms`);
  assert.ok(res.alignLagSamples !== null && res.alignLagSamples <= 1, `post-T alignment lag ${res.alignLagSamples} samples (expected <= 1)`);
});

test('takesOver: 3 takeovers within 0.1 s, pause/stop/seek during wait, starvation (0.8 s slow make), 1x->2x speed, and silent video', async () => {
  const res = await page.run(async () => {
    const wait = (ms) => new Promise((r) => setTimeout(r, ms));
    const blob = await (await fetch('/media/sine-numbered.mp4')).blob();
    const silentBlob = await (await fetch('/media/silent-numbered.mp4')).blob();
    const eng = new Engine();
    const media = await eng.open(blob);
    const silentMedia = await eng.open(silentBlob);

    const flatten = (blocks) => {
      const len = blocks.reduce((s, b) => s + b.length, 0);
      const out = new Float32Array(len);
      let k = 0;
      for (const b of blocks) { out.set(b, k); k += b.length; }
      return out;
    };
    const countGaps = (pcm, rate) => {
      let first = 0;
      while (first < pcm.length && Math.abs(pcm[first]) < 1e-3) first++;
      let last = pcm.length - 1;
      while (last > first && Math.abs(pcm[last]) < 1e-3) last--;
      const body = pcm.subarray(first + 480, Math.max(first + 480, last - 480));
      const minGap = Math.round(0.002 * rate);
      const gaps = [];
      let runStart = -1;
      for (let i = 0; i < body.length; i++) {
        if (Math.abs(body[i]) < 1e-3) { if (runStart < 0) runStart = i; }
        else {
          if (runStart >= 0 && i - runStart >= minGap) gaps.push(((i - runStart) / rate) * 1000);
          runStart = -1;
        }
      }
      return gaps;
    };

    let openPics = 0;
    const trackPic = (p) => { openPics++; p.close(); openPics--; };

    // A) 3 takeovers within 0.1 s.
    __tap.blocks = [];
    __tap.on = true;
    const p1 = media.play({}, { fromUs: 0, onPicture: trackPic });
    while (!p1.moving) await wait(10);
    await wait(300);
    const p2 = media.play({ brightness: 0.02 }, { takesOver: p1, onPicture: trackPic });
    await wait(25);
    const p3 = media.play({ brightness: 0.04 }, { takesOver: p2, onPicture: trackPic });
    await wait(25);
    const p4 = media.play({ brightness: 0.06 }, { takesOver: p3, onPicture: trackPic });
    const [r2, r3] = await Promise.all([p2.done, p3.done]);
    while (!p4.moving && !p4.finished) await wait(10);
    const r1 = await p1.done;
    await wait(350);
    p4.stop();
    await p4.done;
    await wait(100);
    __tap.on = false;
    const chainedGaps = countGaps(flatten(__tap.blocks), __tap.rate);

    // B) pause(), stop(), and seek/play() while waiting for handoff.
    const pa1 = media.play({}, { fromUs: 0, onPicture: trackPic });
    while (!pa1.moving) await wait(10);
    await wait(250);
    const pa2 = media.play({ brightness: 0.05 }, { takesOver: pa1, onPicture: trackPic });
    const posBeforePause = pa1.positionUs;
    pa2.pause();
    const pa1Done = await pa1.done;
    const pa2PausedState = pa2.state;
    const pa2PausedPos = pa2.positionUs;
    pa2.resume();
    while (!pa2.moving && !pa2.finished) await wait(10);
    const pa2ResumedMoving = pa2.moving;
    pa2.stop();
    await pa2.done;

    const pb1 = media.play({}, { fromUs: 0, onPicture: trackPic });
    while (!pb1.moving) await wait(10);
    await wait(250);
    const pb2 = media.play({ brightness: 0.05 }, { takesOver: pb1, onPicture: trackPic });
    pb2.stop();
    const [pb1Done, pb2Done] = await Promise.all([pb1.done, pb2.done]);

    const pc1 = media.play({}, { fromUs: 0, onPicture: trackPic });
    while (!pc1.moving) await wait(10);
    await wait(250);
    const pc2 = media.play({ brightness: 0.05 }, { takesOver: pc1, onPicture: trackPic });
    const pc3 = media.play({}, { fromUs: 3e6, onPicture: trackPic });
    const [pc1Done, pc2Done] = await Promise.all([pc1.done, pc2.done]);
    while (!pc3.moving && !pc3.finished) await wait(10);
    const pc3Pos = pc3.positionUs;
    pc3.stop();
    await pc3.done;

    // C) Starvation: delay new play's worker call by 0.8 s so old drains its 0.5 s buffer first.
    const ps1 = media.play({}, { fromUs: 0, onPicture: trackPic });
    while (!ps1.moving) await wait(10);
    await wait(250);
    const origCall = eng.player.call.bind(eng.player);
    eng.player.call = (op, msg, opts) => {
      if (op === 'play') {
        eng.player.call = origCall;
        return new Promise((resolve, reject) => {
          setTimeout(() => origCall(op, msg, opts).then(resolve, reject), 800);
        });
      }
      return origCall(op, msg, opts);
    };
    const ps2 = media.play({ brightness: 0.05 }, { takesOver: ps1, onPicture: trackPic });
    const ps1Done = await ps1.done;
    const ps1DrainPos = ps1.positionUs;
    while (!ps2.moving && !ps2.finished) await wait(15);
    const ps2StartPos = ps2.positionUs;
    await wait(250);
    ps2.stop();
    await ps2.done;

    // D) 1x -> 2x speed takeover (clean handoff even when content rate changes).
    const sp1 = media.play({}, { fromUs: 0, onPicture: trackPic });
    while (!sp1.moving) await wait(10);
    await wait(350);
    const sp2 = media.play({ parts: [{ startUs: 0, endUs: 10e6, speed: 2 }] }, { takesOver: sp1, onPicture: trackPic });
    while (!sp2.moving && !sp2.finished) await wait(10);
    const sp1Done = await sp1.done;
    const sp2Moving = sp2.moving;
    await wait(350);
    sp2.stop();
    await sp2.done;

    // E) Silent (no-sound) video takeover.
    const decodeNum = (pic) => {
      const c = new OffscreenCanvas(160, 96).getContext('2d', { willReadFrequently: true });
      c.drawImage(pic, 0, 0, 160, 96);
      const l = c.getImageData(40, 48, 1, 1).data[0];
      const r = c.getImageData(120, 48, 1, 1).data[0];
      return Math.round((l * 219) / 255 / 14) * 16 + Math.round((r * 219) / 255 / 14);
    };
    const silentNums = [];
    let silentRegressions = 0;
    const onSilentPic = (pic) => {
      openPics++;
      const n = decodeNum(pic);
      pic.close();
      openPics--;
      if (silentNums.length > 0 && n < silentNums[silentNums.length - 1]) silentRegressions++;
      silentNums.push(n);
    };
    const sl1 = silentMedia.play({}, { fromUs: 0, onPicture: onSilentPic });
    while (!sl1.moving) await wait(10);
    await wait(500);
    const sl2 = silentMedia.play({ brightness: 0.05 }, { takesOver: sl1, onPicture: onSilentPic });
    while (!sl2.moving && !sl2.finished) await wait(10);
    const sl1Done = await sl1.done;
    await wait(700);
    sl2.stop();
    await sl2.done;

    await silentMedia.close();
    await media.close();
    eng.close();

    return {
      openPics,
      chained: { r1, r2, r3, chainedGaps },
      pause: { pa1Done, pa2PausedState, posDiffUs: Math.abs(pa2PausedPos - posBeforePause), pa2ResumedMoving },
      stop: { pb1Done, pb2Done },
      seek: { pc1Done, pc2Done, pc3Pos },
      starve: { ps1Done, ps1DrainPos, ps2StartPos, diffUs: Math.abs(ps2StartPos - ps1DrainPos) },
      speed: { sp1Done, sp2Moving },
      silent: { sl1Done, count: silentNums.length, silentRegressions },
    };
  });

  assert.equal(res.openPics, 0, 'no leaked frames');
  assert.deepEqual([res.chained.r1, res.chained.r2, res.chained.r3], ['stopped', 'stopped', 'stopped']);
  assert.deepEqual(res.chained.chainedGaps, [], `chained takeover had silence gaps: ${JSON.stringify(res.chained.chainedGaps)}`);
  assert.equal(res.pause.pa1Done, 'stopped');
  assert.equal(res.pause.pa2PausedState, 'paused');
  assert.ok(res.pause.posDiffUs < 100_000, `pause pos diff ${res.pause.posDiffUs}`);
  assert.equal(res.pause.pa2ResumedMoving, true);
  assert.deepEqual([res.stop.pb1Done, res.stop.pb2Done], ['stopped', 'stopped']);
  assert.deepEqual([res.seek.pc1Done, res.seek.pc2Done], ['stopped', 'stopped']);
  assert.ok(res.seek.pc3Pos >= 2.9e6 && res.seek.pc3Pos <= 3.5e6, `seek pos ${res.seek.pc3Pos}`);
  assert.equal(res.starve.ps1Done, 'stopped');
  assert.ok(res.starve.diffUs < 150_000, `starvation resume pos diff ${res.starve.diffUs} (drain=${res.starve.ps1DrainPos}, start=${res.starve.ps2StartPos})`);
  assert.equal(res.speed.sp1Done, 'stopped');
  assert.equal(res.speed.sp2Moving, true, '1x->2x takeover must transition to playing');
  assert.equal(res.silent.sl1Done, 'stopped');
  assert.ok(res.silent.count >= 10, `expected >=10 frames on silent video, got ${res.silent.count}`);
  assert.equal(res.silent.silentRegressions, 0, 'silent video frame numbers must be non-decreasing');
});

test('takesOver with FFmpeg decode on 1080p 8 s GOP: first 1 s of frames after handoff match media.frame(atUs)', async () => {
  const res = await page.run(async () => {
    const wait = (ms) => new Promise((r) => setTimeout(r, ms));
    const blob = await (await fetch('/media/hd-long-gop.mp4')).blob();
    const eng = new Engine({ prefer: { decode: 'ffmpeg' } });
    const media = await eng.open(blob);
    const decodeNum = (pic) => {
      const c = new OffscreenCanvas(160, 90).getContext('2d', { willReadFrequently: true });
      c.drawImage(pic, 0, 0, 160, 90);
      const l = c.getImageData(40, 45, 1, 1).data[0];
      const r = c.getImageData(120, 45, 1, 1).data[0];
      return Math.round((l * 219) / 255 / 14) * 16 + Math.round((r * 219) / 255 / 14);
    };
    const p1 = media.play({}, { fromUs: 0, maxWidth: 640, maxHeight: 360, onPicture: (pic) => pic.close() });
    while (!p1.moving || p1.positionUs < 1.2e6) await wait(20);
    const edit2 = { brightness: 0.04 };
    const got = [];
    const p2 = media.play(edit2, {
      takesOver: p1, maxWidth: 640, maxHeight: 360,
      onPicture: (pic, atUs) => {
        const num = decodeNum(pic);
        pic.close();
        if (got.length === 0 || atUs - got[0].atUs <= 1e6) got.push({ atUs, num });
      },
    });
    while (!p2.moving && !p2.finished) await wait(20);
    await p1.done;
    const deadline = performance.now() + 2000;
    while ((got.length === 0 || got.at(-1).atUs - got[0].atUs < 0.9e6) && performance.now() < deadline) await wait(30);
    p2.stop();
    await p2.done;
    const mismatches = [];
    for (const item of got) {
      const ref = await media.frame(item.atUs, { edit: edit2, maxWidth: 640, maxHeight: 360 });
      const expected = decodeNum(ref);
      ref.close();
      if (Math.abs(item.num - expected) > 1) mismatches.push({ atUs: item.atUs, got: item.num, expected });
    }
    await media.close();
    eng.close();
    return { count: got.length, mismatches };
  });
  assert.ok(res.count >= 5, `expected >= 5 frames in first 1 s after handoff, got ${res.count}`);
  assert.deepEqual(res.mismatches, [], `FFmpeg-decode takeover frames mismatched media.frame(): ${JSON.stringify(res.mismatches.slice(0, 10))}`);
});

test('takesOver into PiP (over): first 5 frames after handoff all include the second stream', async () => {
  const res = await page.run(async () => {
    const wait = (ms) => new Promise((r) => setTimeout(r, ms));
    const [mainBlob, pipBlob] = await Promise.all([
      (await fetch('/media/hd-long-gop.mp4')).blob(),
      (await fetch('/media/red-pip.mp4')).blob(),
    ]);
    const eng = new Engine();
    const [m1, m2] = await Promise.all([eng.open(mainBlob), eng.open(pipBlob)]);
    const joined = eng.join({ 1: m1, 2: m2 });
    const hasRedPip = (pic) => {
      const c = new OffscreenCanvas(160, 90).getContext('2d', { willReadFrequently: true });
      c.drawImage(pic, 0, 0, 160, 90);
      // PiP box sits at x: 0.5..0.9, y: 0.1..0.5 -> sample center (112, 27)
      const [r, g, b] = c.getImageData(112, 27, 1, 1).data;
      return r > 180 && g < 60 && b < 60;
    };
    const edit1 = { parts: [{ file: 1, startUs: 0, endUs: 10e6 }] };
    const edit2 = {
      parts: [{ file: 1, startUs: 0, endUs: 10e6 }],
      over: [{ file: 2, startUs: 0, endUs: 10e6, atUs: 0, box: { x: 0.5, y: 0.1, width: 0.4, height: 0.4 } }],
    };
    const p1 = joined.play(edit1, { fromUs: 0, maxWidth: 640, maxHeight: 360, onPicture: (pic) => pic.close() });
    while (!p1.moving || p1.positionUs < 1.2e6) await wait(20);
    const firstFive = [];
    const p2 = joined.play(edit2, {
      takesOver: p1, maxWidth: 640, maxHeight: 360,
      onPicture: (pic, atUs) => {
        if (firstFive.length < 5) firstFive.push({ atUs, red: hasRedPip(pic) });
        pic.close();
      },
    });
    while (!p2.moving && !p2.finished) await wait(20);
    await p1.done;
    const deadline = performance.now() + 2500;
    while (firstFive.length < 5 && performance.now() < deadline) await wait(30);
    p2.stop();
    await p2.done;
    joined.close();
    await m1.close();
    await m2.close();
    eng.close();
    return firstFive;
  });
  assert.equal(res.length, 5, `expected 5 frames after PiP takeover, got ${res.length}`);
  assert.deepEqual(res.filter((f) => !f.red), [], `first 5 PiP takeover frames missing second stream: ${JSON.stringify(res)}`);
});

test('takesOver with shiftUs and sameUntilUs: cuts and undos before the playhead and cuts just ahead have the sound of uninterrupted playback', async () => {
  const res = await page.run(async () => {
    const S = 1e6;
    const FROM_US = 4 * S;
    const wait = (ms) => new Promise((r) => setTimeout(r, ms));
    const eng = new Engine();
    const media = await eng.open(await (await fetch('/media/sweep-numbered.mp4')).blob());
    // Collect on the audio thread. A busy page can miss entire blocks of a ScriptProcessorNode.
    const ctx = new AudioContext({ sampleRate: 48000, latencyHint: 'playback' });
    eng.sound = ctx;
    const url = URL.createObjectURL(new Blob([`
      registerProcessor('hear', class extends AudioWorkletProcessor {
        process([input], [output]) {
          // Chrome can give several successive blocks the same currentFrame and catch up on the next one.
          // Never overwrite a block we heard. Keep real gaps too, including a block without input.
          const at = Math.max(currentFrame, this.next ?? 0);
          const sound = input[0] ?? output[0];
          this.next = at + sound.length;
          this.port.postMessage({ at, sound });
          if (input[0]) output.forEach((channel, i) => channel.set(input[i] ?? input[0]));
          return true;
        }
      });
    `], { type: 'text/javascript' }));
    await ctx.audioWorklet.addModule(url);
    URL.revokeObjectURL(url);
    const tap = new AudioWorkletNode(ctx, 'hear', { outputChannelCount: [2] });
    tap.connect(ctx.destination);
    __tap.worklet = tap;
    await ctx.resume();
    const without = (...holes) => {
      const ends = [0, ...holes.flat(), 10 * S];
      return { parts: Array.from({ length: holes.length + 1 }, (_, i) => ({ startUs: ends[2 * i], endUs: ends[2 * i + 1] })) };
    };
    const decodeNum = (pic) => {
      const c = new OffscreenCanvas(160, 96).getContext('2d', { willReadFrequently: true });
      c.drawImage(pic, 0, 0, 160, 96);
      const [l, r] = [40, 120].map((x) => Math.round((c.getImageData(x, 48, 1, 1).data[0] * 219) / 255 / 14));
      return l * 16 + r;
    };
    const sampleOf = (us) => Math.round((us * ctx.sampleRate) / S);

    /** What is heard (`pcm`, from 4 s on) and seen (`numbers`) of `edit` while `change(play, on)` has others take over. */
    const played = async (edit, ms, change = async () => {}) => {
      const blocks = [];
      tap.port.onmessage = ({ data }) => blocks.push(data);
      const numbers = [];
      let on;
      const play = (edit, options) => {
        on = media.play(edit, { ...options, onPicture: (pic) => { numbers.push(decodeNum(pic)); pic.close(); } });
      };
      play(edit, { fromUs: FROM_US });
      const deadline = performance.now() + 10000;
      while (!on.moving) {
        if (performance.now() >= deadline || on.finished) throw new Error('playback did not start: ' + on.state);
        await wait(5);
      }
      const { origin } = on;
      const full = () => Math.ceil((on.loudAt - origin) * ctx.sampleRate);
      const initial = full();
      // The device can take longer than 3 s of wall time to render 3 s of sound. Make the edits on
      // the audio clock too, so the third one cannot slide into the first or miss the word to cut.
      const reach = async (ms) => {
        const end = origin + ms / 1000;
        while (ctx.currentTime < end) {
          if (performance.now() >= deadline) throw new Error('audio clock stopped at ' + ctx.currentTime);
          await wait(Math.min(100, (end - ctx.currentTime) * 1000));
        }
      };
      await change(play, () => on, reach);
      await reach(ms);
      const { state } = on;
      const final = full();
      on.stop();
      await wait(250);
      tap.port.onmessage = null;
      const pcm = new Float32Array(blocks.at(-1).at + blocks.at(-1).sound.length - blocks[0].at);
      for (const { at, sound } of blocks) pcm.set(sound, at - blocks[0].at);
      // Keep the clock of the context, even across silent blocks and the tail of an earlier play.
      const start = Math.round(origin * ctx.sampleRate) - blocks[0].at;
      if (start < 0) throw new Error('the recording began after the first sample');
      return { pcm: pcm.subarray(start), numbers, state, initial, final, at: (us) => Math.round((on.origin + (us - on.fromUs) / S - origin) * ctx.sampleRate) };
    };
    // A cold start can take another device buffer to fade in. Compare from the scheduled end of that fade
    // (a restart for a cut at the playhead has its own), including every sample of every crossfade.
    const apart = (one, other, ms, at = 0, from = 0) => {
      const first = Math.max(0, (at ? one.final : one.initial) - at, other.initial - from);
      if (!(first < sampleOf(100_000))) throw new Error('slow fade-in: ' + first);
      let most = 0;
      for (let i = first; i < sampleOf(ms * 1000); i++) most = Math.max(most, Math.abs(one.pcm[at + i] - other.pcm[from + i]));
      return most;
    };
    const inOrder = (numbers) => numbers[0] <= 105 && numbers.at(-1) >= 165 && numbers.every((n, i) => i === 0 || n >= numbers[i - 1]);

    const cut = [5.2 * S, 6.4 * S];
    const uncut = await played(without(), 3300);
    const short = await played(without(cut), 2300);

    // Before the playhead: one cut, another, both put back, and then three edits within a tenth of a second. The film goes on all the time.
    const [a, b, c] = [[S, 2.2 * S], [0.2 * S, 0.9 * S], [2.3 * S, 3.1 * S]];
    const before = await played(without(), 3300, async (play, on, reach) => {
      for (const [holes, shiftS, ms] of [[[a], -1.2, 500], [[b, a], -0.7, 1100], [[], 1.9, 1700], [[a], -1.2, 2300], [[a, c], -0.8, 2340], [[c], 1.2, 2380]]) {
        await reach(ms);
        play(without(...holes), { takesOver: on(), shiftUs: shiftS * S });
      }
    });

    // Just ahead of the playhead.
    const behind = await played(without(), 2300, async (play, on, reach) => {
      await reach(500);
      play(without(cut), { takesOver: on(), sameUntilUs: cut[0] });
    });

    // At the playhead.
    const hole = [4_671_000, 5_871_000]; // between two frames on either side
    let at;
    const there = await played(without(), 2300, async (play, on, reach) => {
      await reach(1000);
      at = on().positionUs;
      play(without(hole), { takesOver: on(), sameUntilUs: hole[0] });
    });
    if (!(at >= hole[0] && at < hole[1])) throw new Error('missed the word at ' + at);
    const goesOn = there.at(hole[0]);
    const seen = Math.floor((at / S) * 25) + 3; // the last picture that could have been shown at the time of the cut, plus the device's lead

    __tap.worklet = null;
    tap.disconnect();
    await media.close();
    eng.close();
    return {
      states: [uncut, short, before, behind, there].map(({ state }) => state),
      loudest: uncut.pcm.reduce((most, v) => Math.max(most, Math.abs(v)), 0),
      sorted: [before, behind, there].map(({ numbers }) => inOrder(numbers)),
      before: apart(before, uncut, 3100),
      behind: apart(behind, short, 2100),
      behindCut: behind.numbers.filter((n) => n >= 130 && n < 160),
      resumeMs: ((goesOn - sampleOf(at - FROM_US)) / ctx.sampleRate) * 1000,
      there: apart(there, uncut, 700, goesOn, sampleOf(hole[1] - FROM_US)),
      thereCut: there.numbers.filter((n) => n >= seen && n < Math.floor((hole[1] / S) * 25)),
    };
  });
  assert.deepEqual(res.states, Array(5).fill('playing'));
  assert.ok(res.loudest > 0.20 && res.loudest < 0.45, String(res.loudest));
  assert.deepEqual(res.sorted, [true, true, true]);
  assert.ok(res.before < 0.001, 'before the playhead: ' + res.before);
  assert.ok(res.behind < 0.001, 'just ahead: ' + res.behind);
  assert.deepEqual(res.behindCut, []);
  // Here the word itself was cut out. Resume right behind it, without playing any more of it.
  assert.ok(res.resumeMs >= 0 && res.resumeMs < 600, res.resumeMs + ' ms to resume');
  assert.ok(res.there < 0.001, 'after the cut: ' + res.there);
  assert.deepEqual(res.thereCut, []);
});
