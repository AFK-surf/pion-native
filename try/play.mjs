// play.mjs FILE: plays it in the Chrome of this machine, to its end. Prints one line.
import http from 'node:http'; import fs from 'node:fs'; import os from 'node:os'; import path from 'node:path'; import { spawn } from 'node:child_process'
const file = process.argv[2], size = fs.statSync(file).size
const chrome = [process.env.CHROME_BIN, '/usr/bin/google-chrome', '/Applications/Google Chrome.app/Contents/MacOS/Google Chrome', 'C:/Program Files/Google/Chrome/Application/chrome.exe'].find(p => p && fs.existsSync(p))
const page = `<video id=v src=/f.mp4 autoplay></video><script>
const say = o => fetch('/done', {method:'POST', body: JSON.stringify(o)})
v.onended = () => { const q = v.getVideoPlaybackQuality(); say({ok:1, seconds:v.duration, width:v.videoWidth, height:v.videoHeight, shown:q.totalVideoFrames, dropped:q.droppedVideoFrames}) }
v.onerror = () => say({ok:0, error:v.error.code + ' ' + v.error.message})</script>`
let child
const end = (line, code) => { console.log(line); child?.kill(); server.close(); setTimeout(() => process.exit(code), 500) }
const server = http.createServer((q, s) => {
  if (q.url === '/') { s.setHeader('content-type', 'text/html'); return s.end(page) }
  if (q.url === '/done') { let b = ''; q.on('data', d => b += d).on('end', () => { s.end(); end('Chrome played it: ' + b, JSON.parse(b).ok ? 0 : 1) }); return }
  if (q.url !== '/f.mp4') { s.statusCode = 404; return s.end() }
  const m = /bytes=(\d+)-(\d*)/.exec(q.headers.range ?? ''), from = m ? +m[1] : 0, to = m && m[2] ? +m[2] : size - 1
  s.writeHead(m ? 206 : 200, { 'content-type': 'video/mp4', 'accept-ranges': 'bytes', 'content-length': to - from + 1, ...(m && { 'content-range': `bytes ${from}-${to}/${size}` }) })
  fs.createReadStream(file, { start: from, end: to }).on('error', () => s.destroy()).pipe(s)
}).listen(0, '127.0.0.1', () => {
  child = spawn(chrome, ['--headless=new', '--no-sandbox', '--mute-audio', '--no-first-run', '--autoplay-policy=no-user-gesture-required', '--user-data-dir=' + fs.mkdtempSync(path.join(os.tmpdir(), 'pl')), `http://127.0.0.1:${server.address().port}/`], { stdio: 'ignore' })
  child.on('error', e => end('no Chrome: ' + e, 1))
})
setTimeout(() => end('Chrome did not come to the end in 60 s', 1), 60000).unref()
