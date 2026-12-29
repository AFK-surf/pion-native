// The functions of `native/pion_ffmpeg_web_scale.h` against those of FFmpeg whose place they take: `scale.c` has both make the same pictures, of
// random kinds, sizes and contents, and holds one against the other. It is compiled here, with the libraries that the engine is linked with
// (`sh build.sh libs`), so CI runs it beside the link. After a change to those functions run it once more with
// EMCC_CFLAGS=-fsanitize=address, which finds what they read outside of a picture, and takes a minute or two.

import assert from 'node:assert/strict';
import { execFile } from 'node:child_process';
import { mkdtemp, readFile, rm } from 'node:fs/promises';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import { after, before, test } from 'node:test';
import { fileURLToPath } from 'node:url';
import { promisify } from 'node:util';

const SEEDS = [1, 2, 3, 4]; // each in a process of its own
const PICTURES = 2000;
const LEAST = 100; // times that each kind of function is ours at least, or it is not tried here

const run = promisify(execFile);
const web = fileURLToPath(new URL('..', import.meta.url));
let dir;

before(async () => {
  dir = await mkdtemp(join(tmpdir(), 'scale-'));
  const build = process.env.BUILD_DIR ?? join(web, 'build');
  const [, version] = /^FFMPEG_VERSION=(.+)$/m.exec(await readFile(join(web, 'build.sh'), 'utf8'));
  const env = { ...process.env, EM_CONFIG: join(build, 'emsdk/.emscripten'), EMCC_SKIP_SANITY_CHECK: '1' };
  const emcc = (...args) => run(join(build, 'emsdk/upstream/emscripten/emcc'), args, { env });
  await emcc(
    '-std=gnu11', '-O3', '-msimd128', '-Wall', '-Wextra', '-Werror', `-I${join(web, 'native')}`, '-isystem', join(build, `ffmpeg-${version}`), '-isystem', join(build, 'simd/obj'),
    '-c', join(web, 'test/scale.c'), '-o', join(dir, 'scale.o'),
  );
  await emcc(
    '-O1', '-msimd128', join(dir, 'scale.o'), join(build, 'simd/lib/libswscale.a'), join(build, 'simd/lib/libavutil.a'),
    '-Wl,--wrap=ff_sws_init_scale,--wrap=ff_sws_lut3d_apply,--wrap=ff_sws_color_map_generate_static',
    '-sALLOW_MEMORY_GROWTH=1', '-sSTACK_SIZE=2MB', '-sENVIRONMENT=node', '-o', join(dir, 'scale.js'),
  );
});

after(() => rm(dir, { recursive: true, force: true }));

test('scales as FFmpeg does by itself, to the last bit', async () => {
  const said = await Promise.all(SEEDS.map((seed) => run(process.execPath, [join(dir, 'scale.js'), seed, PICTURES])));
  const ours = new Map();
  for (const { stdout } of said) {
    const lines = stdout.trimEnd().split('\n');
    const all = JSON.parse(lines.pop());
    assert.deepEqual(lines, []);
    assert.ok(all.made > PICTURES * 0.8, `only ${all.made} of ${PICTURES} pictures were made`);
    for (const [name, times] of Object.entries(all.ours)) ours.set(name, (ours.get(name) ?? 0) + times);
  }
  for (const [name, times] of ours) assert.ok(times >= LEAST, `${name} was ours only ${times} times`);
});
