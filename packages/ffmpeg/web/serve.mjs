// Serves this directory on http://localhost:8080 (PORT sets another): `node serve.mjs`.

import { createReadStream } from 'node:fs';
import { stat } from 'node:fs/promises';
import { createServer } from 'node:http';
import { extname, join, normalize } from 'node:path';
import { fileURLToPath } from 'node:url';

const root = fileURLToPath(new URL('.', import.meta.url));
const types = {
  '.html': 'text/html; charset=utf-8', '.js': 'text/javascript', '.mjs': 'text/javascript', '.css': 'text/css',
  '.wasm': 'application/wasm', '.mp4': 'video/mp4', '.svg': 'image/svg+xml', '.md': 'text/plain; charset=utf-8', '.sh': 'text/plain; charset=utf-8',
};

export function serve(port, extra = {}) {
  const server = createServer(async (request, response) => {
    let path;
    try {
      path = decodeURIComponent(new URL(request.url, 'http://localhost').pathname);
    } catch {
      return response.writeHead(400).end();
    }
    if (path === '/') return response.writeHead(302, { location: '/test/engine.html' }).end();
    const mounted = Object.keys(extra).find((prefix) => path.startsWith(prefix));
    const file = mounted
      ? join(extra[mounted], normalize(`/${path.slice(mounted.length)}`))
      : join(root, normalize(path.endsWith('/') ? `${path}index.html` : path));
    try {
      const { size } = await stat(file);
      const headers = {
        'content-type': types[extname(file)] ?? 'application/octet-stream', 'accept-ranges': 'bytes', 'cache-control': 'no-cache',
      };
      const range = /^bytes=(\d+)-(\d*)$/.exec(request.headers.range ?? '');
      const start = range ? Number(range[1]) : 0;
      const end = range?.[2] ? Math.min(Number(range[2]), size - 1) : size - 1;
      if (start > end && size > 0) return response.writeHead(416, { 'content-range': `bytes */${size}` }).end();
      headers['content-length'] = size === 0 ? 0 : end - start + 1;
      if (range) headers['content-range'] = `bytes ${start}-${end}/${size}`;
      response.writeHead(range ? 206 : 200, headers);
      if (request.method === 'HEAD' || size === 0) return response.end();
      createReadStream(file, { start, end }).on('error', () => response.destroy()).pipe(response);
    } catch {
      response.writeHead(404).end();
    }
  });
  return new Promise((resolve) => server.listen(port, '127.0.0.1', () => resolve(server)));
}

if (process.argv[1] === fileURLToPath(import.meta.url)) {
  const server = await serve(Number(process.env.PORT ?? 8080));
  console.log(`http://localhost:${server.address().port}`);
}
