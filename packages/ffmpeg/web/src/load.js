// Static loader for the Emscripten Wasm core, kept separate from `ffmpeg.js` so Node unit tests
// can import `ffmpeg.js` and `transcode.js` without building `dist/ffmpeg-core.mjs`.

import createCore from '../dist/ffmpeg-core.mjs';
import { Ffmpeg } from './ffmpeg.js';

export async function loadFfmpeg(options = {}) {
  return new Ffmpeg(await createCore(options));
}
