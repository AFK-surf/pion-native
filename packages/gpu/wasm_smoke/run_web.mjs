#!/usr/bin/env node
// Runs `packages/gpu/wasm_smoke` compiled to wasm32 inside headless Chrome/Chromium
// over WebGL2 (SwiftShader) and verifies both rendering parity (`ALL_PASS`) and
// that opening 20 concurrent `Device`s does not evict an external host WebGL2 canvas.
//
// Usage:
//   node packages/gpu/wasm_smoke/run_web.mjs <pion_wasm_rt_web.mjs> <pion_gpu_webgl2.mjs> <smoke.wasm>

import http from "node:http";
import fs from "node:fs";
import os from "node:os";
import path from "node:path";
import { spawn, spawnSync } from "node:child_process";

const [rtPath, gpuBridgePath, wasmPath] = process.argv.slice(2);
if (!rtPath || !gpuBridgePath || !wasmPath) {
  console.error("Usage: node run_web.mjs <pion_wasm_rt_web.mjs> <pion_gpu_webgl2.mjs> <smoke.wasm>");
  process.exit(2);
}

function findChrome() {
  if (process.env.CHROME_BIN && fs.existsSync(process.env.CHROME_BIN)) {
    return process.env.CHROME_BIN;
  }
  for (const name of ["google-chrome", "chromium", "chromium-browser"]) {
    const r = spawnSync("which", [name], { encoding: "utf8" });
    if (r.status === 0 && r.stdout.trim()) return r.stdout.trim();
  }
  return null;
}

const chromeBin = findChrome();
if (!chromeBin) {
  console.error("ERROR: no Chrome/Chromium binary found (checked CHROME_BIN, google-chrome, chromium, chromium-browser)");
  process.exit(1);
}

let resolveResult;
const resultPromise = new Promise((r) => (resolveResult = r));

const html = `<!doctype html>
<html><body><pre id="out"></pre><script type="module">
import { createPionRuntime } from "/pion_wasm_rt_web.mjs";
import { attachGpuBridge } from "/pion_gpu_webgl2.mjs";
try {
  // 1. Create an external host WebGL2 canvas BEFORE initializing the bridge.
  const hostCanvas = document.createElement("canvas");
  hostCanvas.width = 16;
  hostCanvas.height = 16;
  const hostGl = hostCanvas.getContext("webgl2");
  if (!hostGl || hostGl.isContextLost()) {
    throw new Error("failed to create host WebGL2 canvas");
  }

  // 2. Run the full Pion wasm32 GPU smoke binary.
  const resp = await fetch("/app.wasm");
  const bytes = await resp.arrayBuffer();
  const rt = createPionRuntime();
  const bridge = attachGpuBridge(rt);
  const { instance } = await WebAssembly.instantiate(bytes, rt.imports);
  rt.bindExports(instance.exports);
  const rc = (instance.exports.main || instance.exports._start)(0, 0n);

  // 3. Regression: open 20 concurrent Devices and close all 20; host canvas must stay alive.
  const devs = [];
  for (let i = 0; i < 20; i++) {
    const h = bridge.fns.pion_gpu_device_new(0n);
    if (h <= 0n) throw new Error("20-device regression: device_new #" + i + " failed with " + h);
    devs.push(h);
  }
  for (const h of devs) {
    bridge.fns.pion_gpu_device_close(h);
  }
  if (hostGl.isContextLost()) {
    throw new Error("20-device regression: external host WebGL2 canvas context was evicted!");
  }
  const hostSurvive = !hostGl.isContextLost();

  bridge.dispose();
  const loseHost = hostGl.getExtension("WEBGL_lose_context");
  if (loseHost) loseHost.loseContext();

  const stdout = rt.getStdout() + "HOST_CANVAS_SURVIVED_20_DEVICES=" + hostSurvive + "\\n";
  document.getElementById("out").textContent = stdout;
  await fetch("/done", {
    method: "POST",
    headers: { "content-type": "application/json" },
    body: JSON.stringify({
      ok: true,
      exitCode: typeof rc === "number" ? rc : 0,
      stdout,
      stderr: rt.getStderr(),
    }),
  });
} catch (err) {
  const msg = String(err && err.stack ? err.stack : err);
  document.getElementById("out").textContent = "ERROR: " + msg;
  await fetch("/done", {
    method: "POST",
    headers: { "content-type": "application/json" },
    body: JSON.stringify({ ok: false, error: msg }),
  });
}
</script></body></html>`;

const seenReqs = [];
const server = http.createServer((req, res) => {
  seenReqs.push(`${req.method} ${req.url}`);
  if (req.url === "/") {
    res.writeHead(200, { "content-type": "text/html; charset=utf-8" });
    res.end(html);
  } else if (req.url === "/pion_wasm_rt_web.mjs") {
    res.writeHead(200, { "content-type": "application/javascript; charset=utf-8" });
    res.end(fs.readFileSync(rtPath));
  } else if (req.url === "/pion_gpu_webgl2.mjs") {
    res.writeHead(200, { "content-type": "application/javascript; charset=utf-8" });
    res.end(fs.readFileSync(gpuBridgePath));
  } else if (req.url === "/app.wasm") {
    res.writeHead(200, { "content-type": "application/wasm" });
    res.end(fs.readFileSync(wasmPath));
  } else if (req.url === "/done" && req.method === "POST") {
    let body = "";
    req.on("data", (c) => (body += c));
    req.on("end", () => {
      res.writeHead(200);
      res.end("ok");
      resolveResult(JSON.parse(body));
    });
  } else {
    res.writeHead(404);
    res.end("not found");
  }
});

await new Promise((r) => server.listen(0, "127.0.0.1", r));
const { port } = server.address();
const url = `http://127.0.0.1:${port}/`;
const userDataDir = fs.mkdtempSync(path.join(os.tmpdir(), "pion-gpu-chrome-"));

const chrome = spawn(
  chromeBin,
  [
    "--headless=new",
    "--no-sandbox",
    "--disable-gpu-sandbox",
    "--no-first-run",
    "--no-default-browser-check",
    "--disable-extensions",
    "--disable-background-networking",
    "--disable-dev-shm-usage",
    "--use-gl=angle",
    "--use-angle=swiftshader",
    "--enable-unsafe-swiftshader",
    `--user-data-dir=${userDataDir}`,
    url,
  ],
  { stdio: ["ignore", "pipe", "pipe"] }
);

let chromeStdout = "";
let chromeStderr = "";
chrome.stdout.on("data", (d) => (chromeStdout += d.toString()));
chrome.stderr.on("data", (d) => (chromeStderr += d.toString()));

let chromeExited = false;
let resolveChromeExit;
const chromeExitPromise = new Promise((r) => (resolveChromeExit = r));

chrome.on("error", (err) => {
  chromeExited = true;
  resolveChromeExit();
  resolveResult({
    ok: false,
    error: `Failed to spawn Chrome: ${err}`,
  });
});

chrome.on("exit", (code, signal) => {
  chromeExited = true;
  resolveChromeExit();
  resolveResult({
    ok: false,
    error: `Chrome exited (${code ?? signal}) without /done.\nRequests: ${seenReqs.join(", ")}\nStdout:\n${chromeStdout}\nStderr:\n${chromeStderr}`,
  });
});

async function cleanup(force = false) {
  try { server.close(); } catch (_) {}
  if (!chromeExited) {
    try { chrome.kill(force ? "SIGKILL" : "SIGTERM"); } catch (_) {}
    await Promise.race([
      chromeExitPromise,
      new Promise((r) => setTimeout(r, 2000)),
    ]);
    if (!chromeExited) {
      try { chrome.kill("SIGKILL"); } catch (_) {}
      await Promise.race([
        chromeExitPromise,
        new Promise((r) => setTimeout(r, 1000)),
      ]);
    }
  }
  try { fs.rmSync(userDataDir, { recursive: true, force: true, maxRetries: 5, retryDelay: 50 }); } catch (_) {}
}

const timer = setTimeout(async () => {
  await cleanup(true);
  console.error(`TIMEOUT waiting for WebGL2 smoke test.\nRequests: ${seenReqs.join(", ")}\nChrome stderr:\n${chromeStderr}`);
  process.exit(2);
}, 60000); // CI runs it beside everything else

const res = await resultPromise;
clearTimeout(timer);
await cleanup();

if (!res.ok) {
  console.error("WEBGL2 SMOKE ERROR:\n" + res.error);
  process.exit(1);
}
process.stdout.write(res.stdout);
if (res.stderr) process.stderr.write("STDERR:\n" + res.stderr);
if (res.exitCode !== 0 || !res.stdout.includes("ALL_PASS") || !res.stdout.includes("HOST_CANVAS_SURVIVED_20_DEVICES=true")) {
  console.error("WEBGL2 SMOKE FAILED: missing ALL_PASS or HOST_CANVAS_SURVIVED_20_DEVICES=true (exitCode=" + res.exitCode + ")");
  process.exit(1);
}
process.exit(0);
