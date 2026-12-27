// Mobile viewport (412x915 DPR=3) 3-clip memory & desktop speed benchmark for packages/ffmpeg/web.
//
// Usage:
//   node bench/mobile-memory.mjs [media-dir]
//
// If [media-dir] is omitted, generates synthetic 4K SDR, 1080p SDR, and 4K 10-bit HLG HDR clips in a temporary
// directory using system ffmpeg. Uses an independent background sampler process (`proc_pid_rusage` ri_phys_footprint
// on macOS at ~25 ms intervals; `/proc/<pid>/status` VmRSS on Linux) with async PID refresh so sampling never blocks
// or stretches intervals during open, play, or export. Reports per-phase peaks for both `renderer + gpu-process`
// (the 600 MB mobile budget) and full Chrome (`main + utility + renderer + gpu-process`), along with observed
// sample intervals and a 1280x800 desktop SDR 1080p/4K export speed guard.

import { execFile, execFileSync, spawn } from 'node:child_process';
import { existsSync } from 'node:fs';
import { mkdtemp, rm } from 'node:fs/promises';
import { tmpdir } from 'node:os';
import { join, resolve } from 'node:path';
import { serve } from '../serve.mjs';
import { launch } from '../test/chrome.mjs';

const givenDir = process.argv[2] ? resolve(process.argv[2]) : null;
const tempDir = givenDir ? null : await mkdtemp(join(tmpdir(), 'ffmpeg-web-mobile-mem-'));
const mediaDir = givenDir ?? tempDir;

const FILES = {
  sdr4k: 'clip1_4k_sdr.mp4',
  sdr1080: 'clip2_1080p_sdr.mp4',
  hdr4k: 'clip3_4k_hdr_hlg.mp4',
};

function ensureMedia(dir) {
  const mk = (name, args) => {
    const out = join(dir, name);
    if (existsSync(out)) return;
    execFileSync('ffmpeg', ['-v', 'error', '-y', ...args, out], { stdio: 'inherit' });
  };
  mk(FILES.sdr4k, [
    '-f', 'lavfi', '-i', 'testsrc2=size=3840x2160:rate=30:duration=4',
    '-f', 'lavfi', '-i', 'sine=f=440:r=48000:d=4',
    '-c:v', 'libx264', '-preset', 'ultrafast', '-crf', '26', '-pix_fmt', 'yuv420p',
    '-c:a', 'aac', '-b:a', '128k',
  ]);
  mk(FILES.sdr1080, [
    '-f', 'lavfi', '-i', 'testsrc2=size=1920x1080:rate=30:duration=4',
    '-f', 'lavfi', '-i', 'sine=f=660:r=48000:d=4',
    '-c:v', 'libx264', '-preset', 'ultrafast', '-crf', '24', '-pix_fmt', 'yuv420p',
    '-c:a', 'aac', '-b:a', '128k',
  ]);
  // 4K 10-bit HLG HDR (HEVC Main10 if available, else libx265).
  if (!existsSync(join(dir, FILES.hdr4k))) {
    const common = [
      '-f', 'lavfi', '-i', 'testsrc2=size=3840x2160:rate=30:duration=4',
      '-f', 'lavfi', '-i', 'sine=f=520:r=48000:d=4',
      '-vf', 'format=yuv420p10le,setparams=color_primaries=bt2020:color_trc=arib-std-b67:colorspace=bt2020nc',
      '-color_primaries', 'bt2020', '-color_trc', 'arib-std-b67', '-colorspace', 'bt2020nc',
      '-c:a', 'aac', '-b:a', '128k',
    ];
    try {
      execFileSync('ffmpeg', ['-v', 'error', '-y', ...common, '-c:v', 'hevc_videotoolbox', '-profile:v', 'main10', '-b:v', '18M', '-tag:v', 'hvc1', join(dir, FILES.hdr4k)]);
    } catch {
      execFileSync('ffmpeg', ['-v', 'error', '-y', ...common, '-c:v', 'libx265', '-preset', 'ultrafast', '-crf', '26', '-tag:v', 'hvc1', join(dir, FILES.hdr4k)]);
    }
  }
}

const DARWIN_SAMPLER = `
import ctypes, json, select, sys, time
lib = ctypes.CDLL('/usr/lib/libproc.dylib', use_errno=True)
get = lib.proc_pid_rusage
get.argtypes = [ctypes.c_int, ctypes.c_int, ctypes.c_void_p]
get.restype = ctypes.c_int
info = (ctypes.c_uint64 * 64)()
pids = []
while True:
  if select.select([sys.stdin], [], [], 0.025)[0]:
    row = sys.stdin.readline()
    if not row: break
    pids = json.loads(row)
  if not pids: continue
  totals = {}
  for pid, kind in pids:
    if not get(int(pid), 2, ctypes.byref(info)):
      totals[kind] = totals.get(kind, 0) + info[9]
  if 'renderer' not in totals or 'gpu-process' not in totals: continue
  out = {k: round(v / 1048576) for k, v in totals.items()}
  out['tabGpu'] = round((totals.get('renderer', 0) + totals.get('gpu-process', 0)) / 1048576)
  out['total'] = round(sum(totals.values()) / 1048576)
  out['t'] = round(time.time() * 1000)
  print(json.dumps(out), flush=True)
`;

const LINUX_SAMPLER = `
import json, select, sys, time
pids = []
while True:
  if select.select([sys.stdin], [], [], 0.025)[0]:
    row = sys.stdin.readline()
    if not row: break
    pids = json.loads(row)
  if not pids: continue
  totals = {}
  for pid, kind in pids:
    try:
      with open(f'/proc/{pid}/status') as f:
        for line in f:
          if line.startswith('VmRSS:'):
            totals[kind] = totals.get(kind, 0) + int(line.split()[1]) * 1024
            break
    except OSError:
      pass
  if 'renderer' not in totals or 'gpu-process' not in totals: continue
  out = {k: round(v / 1048576) for k, v in totals.items()}
  out['tabGpu'] = round((totals.get('renderer', 0) + totals.get('gpu-process', 0)) / 1048576)
  out['total'] = round(sum(totals.values()) / 1048576)
  out['t'] = round(time.time() * 1000)
  print(json.dumps(out), flush=True)
`;

/** Independent high-frequency (~25 ms) memory sampler that runs outside the browser driver loop. */
function startSampler(rootPid) {
  const proc = spawn('python3', ['-c', process.platform === 'darwin' ? DARWIN_SAMPLER : LINUX_SAMPLER], { stdio: ['pipe', 'pipe', 'inherit'] });
  const samples = [];
  let buf = '';
  proc.stdout.on('data', (chunk) => {
    buf += chunk.toString();
    for (let idx = buf.indexOf('\n'); idx !== -1; idx = buf.indexOf('\n')) {
      const line = buf.slice(0, idx).trim();
      buf = buf.slice(idx + 1);
      if (line) samples.push(JSON.parse(line));
    }
  });
  let refreshing = false;
  let stopped = false;
  const refreshPids = () => new Promise((done) => {
    if (stopped || refreshing) return done();
    refreshing = true;
    execFile('ps', ['-axww', '-o', 'pid=,ppid=,command='], { maxBuffer: 1 << 26 }, (err, stdout) => {
      refreshing = false;
      if (!err && !stopped && proc.stdin.writable) {
        const rows = stdout.trim().split('\n').map((l) => /^\s*(\d+)\s+(\d+)\s+(.*)$/.exec(l)).filter(Boolean);
        const mine = new Set([String(rootPid)]);
        for (let before = 0; before !== mine.size; ) {
          before = mine.size;
          for (const [, pid, parent] of rows) if (mine.has(parent)) mine.add(pid);
        }
        const list = [];
        for (const [, pid, , command] of rows) {
          if (!mine.has(pid)) continue;
          list.push([pid, /--type=([\w-]+)/.exec(command)?.[1] ?? 'main']);
        }
        proc.stdin.write(`${JSON.stringify(list)}\n`);
      }
      done();
    });
  });
  const timer = setInterval(() => { refreshPids(); }, 150);
  refreshPids();
  const stripT = (s) => {
    if (!s) return { renderer: 0, 'gpu-process': 0, tabGpu: 0, total: 0 };
    const { t: _, ...rest } = s;
    return rest;
  };
  return {
    async sync() {
      await refreshPids();
      await sleep(60);
    },
    latest() {
      return stripT(samples.at(-1));
    },
    peakBetween(t0, t1) {
      const seg = samples.filter((s) => s.t >= t0 && s.t <= t1);
      let best = seg[0] ?? samples.at(-1);
      for (const s of seg) if (s.tabGpu > best.tabGpu) best = s;
      const dts = [];
      for (let i = 1; i < seg.length; i++) dts.push(seg[i].t - seg[i - 1].t);
      dts.sort((a, b) => a - b);
      const medMs = dts.length ? dts[dts.length >> 1] : 0;
      const maxMs = dts.length ? dts.at(-1) : 0;
      return { ...stripT(best), samples: seg.length, intervalMs: { median: medMs, max: maxMs } };
    },
    stop() {
      stopped = true;
      clearInterval(timer);
      proc.stdin.end();
      proc.kill();
    },
  };
}

const sleep = (ms) => new Promise((r) => setTimeout(r, ms));

ensureMedia(mediaDir);
const server = await serve(0, { '/media/': `${mediaDir}/` });
const port = server.address().port;

async function runMobileScenario(shortSide) {
  const chrome = await launch({ args: ['--window-size=412,915'] });
  const sampler = startSampler(chrome.pid);
  try {
    const page = await chrome.page(`http://localhost:${port}/test/engine.html`, { width: 412, height: 915, scale: 3, mobile: true });
    await page.until(() => window.ready);
    await sampler.sync();
    const blank = sampler.latest();

    const tOpen0 = Date.now();
    await page.run(async (files) => {
      window.__eng = new Engine();
      const load = async (name) => window.__eng.open(await (await fetch(`/media/${name}`)).blob());
      window.__m = [await load(files.sdr4k), await load(files.sdr1080), await load(files.hdr4k)];
      window.__reel = window.__eng.join({ 1: window.__m[0], 2: window.__m[1], 3: window.__m[2] });
      for (const m of window.__m) {
        const f = await m.frame(5e5, { maxWidth: 1236, maxHeight: 1236 });
        f?.close();
        await m.thumbnails([0, 1e6, 2e6, 3e6], ({ bitmap }) => bitmap?.close(), { maxWidth: 180, maxHeight: 120 });
      }
    }, FILES);
    await sampler.sync();
    const openPeak = sampler.peakBetween(tOpen0, Date.now());
    const afterOpen = sampler.latest();

    await sleep(5800); // past REST_MS (1s) + GPU_IDLE_MS (4s)
    await sampler.sync();
    const afterIdle5s = sampler.latest();

    const tPlay0 = Date.now();
    await page.run(async () => {
      let n = 0;
      const pb = window.__m[2].play({}, { fromUs: 0, maxWidth: 1236, maxHeight: 1236, onPicture: (p) => { n++; p.close(); if (n >= 40) pb.stop(); } });
      await pb.done;
    });
    await sampler.sync();
    const playPeak = sampler.peakBetween(tPlay0, Date.now());
    await sleep(1800);
    await sampler.sync();
    const afterPlayIdle = sampler.latest();

    const tExp0 = Date.now();
    const exp = await page.run(async (shortSide) => {
      const edit = {
        canvas: { width: 1920, height: 1080, fps: 30 },
        parts: [
          { file: 1, startUs: 0, endUs: 4e6 },
          { file: 2, startUs: 0, endUs: 4e6 },
          { file: 3, startUs: 0, endUs: 4e6 },
        ],
      };
      const t0 = performance.now();
      const done = await window.__reel.export(edit, { shortSide, copy: 'never', sink: 'memory' });
      const wallMs = Math.round(performance.now() - t0);
      const info = { wallMs, workerMs: Math.round(done.ms), bytes: done.bytes, decodedBy: done.decodedBy, encodedBy: done.encodedBy, wasmMB: Math.round((done.memoryBytes ?? 0) / 1048576) };
      await done.release();
      return info;
    }, shortSide);
    const tExp1 = Date.now();
    const peak = sampler.peakBetween(tExp0, tExp1);
    await sleep(600);
    await sampler.sync();
    const afterExport = sampler.latest();
    console.log(`[MOBILE_${shortSide}P]`, JSON.stringify({ blank, openPeak, afterOpen, afterIdle5s, playPeak, afterPlayIdle, peak, afterExport, exp }));
    return { openPeak, afterIdle5s, playPeak, peak, afterExport, exp };
  } finally {
    sampler.stop();
    await chrome.close();
  }
}

async function runDesktopSpeedGuard() {
  const chrome = await launch({ args: ['--window-size=1280,800'] });
  try {
    const page = await chrome.page(`http://localhost:${port}/test/engine.html`);
    await page.until(() => window.ready);
    const res = await page.run(async (files) => {
      const eng = new Engine();
      try {
        const m1080 = await eng.open(await (await fetch(`/media/${files.sdr1080}`)).blob());
        const m4k = await eng.open(await (await fetch(`/media/${files.sdr4k}`)).blob());
        const t1080 = performance.now();
        const e1080 = await m1080.export({ brightness: 0.05 }, { shortSide: 1080, copy: 'never', sink: 'memory' });
        const wall1080 = Math.round(performance.now() - t1080);
        const ms1080 = Math.round(e1080.ms);
        await e1080.release();
        const t4k = performance.now();
        const e4k = await m4k.export({ brightness: 0.05 }, { shortSide: 2160, copy: 'never', sink: 'memory' });
        const wall4k = Math.round(performance.now() - t4k);
        const ms4k = Math.round(e4k.ms);
        await e4k.release();
        return { wall1080, ms1080, wall4k, ms4k, by1080: `${e1080.decodedBy}/${e1080.encodedBy}`, by4k: `${e4k.decodedBy}/${e4k.encodedBy}` };
      } finally {
        eng.close();
      }
    }, FILES);
    console.log('[DESKTOP_SPEED]', JSON.stringify(res));
    return res;
  } finally {
    await chrome.close();
  }
}

try {
  await runMobileScenario(720);
  await runMobileScenario(1080);
  await runDesktopSpeedGuard();
} finally {
  server.close();
  if (tempDir) await rm(tempDir, { recursive: true, force: true });
}
