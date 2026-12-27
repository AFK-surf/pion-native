// A GIF of an edited video. All its pictures share 256 colours, which FFmpeg looks for in all of them (`palettegen`)
// before it writes the first (`paletteuse`), so the video is gone through twice; only one picture is held at a time.

import { framesUntil, lengthUs, withPicture } from './edit.js';
import { abortOf, breathe, layOver, madeBy, openExport, pumpOf, runExport, sidesOf } from './transcode.js';

const SHARE = 0.45; // of the whole time, what the first round takes

/** As `transcode`, but for a GIF: `inputs` are those of `inputsOf` with `joined`, which brings all colours to those of a screen. */
export async function makeGif(ff, { output, edit, size, overlays = [], compact = false, signal, onProgress, ...from }) {
  const total = lengthUs(edit);
  size = withPicture(size, edit); // one picture is the least
  const { aborted, letGo } = abortOf(signal);
  let peak = ff.memoryBytes;
  let gif = null;

  /** All pictures into `gif`; `told` makes the progress of the whole of that of this round. */
  const round = async (told) => {
    const { job, parts } = openExport(ff, { ...from, edit, size }, null);
    let ended = false;
    let us = 0; // up to where the pictures are done
    const move = async () => {
      for (let n = 0; !ended;) {
        const f = job.pull();
        if (f === null && sides !== null && job.waits && sides.join()) continue;
        if (f === null) break;
        if (f === false) ended = true;
        else {
          gif.push(job);
          us = ((f.number + 1) * 1e6 * size.fpsDen) / size.fpsNum;
        }
        if (++n % 16 > 0) continue;
        await breathe(); // a picture that stays for long is many at once
        pump.check();
      }
      const written = output.settle();
      if (written) await Promise.race([written, aborted]);
      sides?.lookAhead(us);
      return !(sides !== null && job.waits);
    };
    const pump = pumpOf(ff, job, { inputs: from.inputs, parts, edit, size, signal, move, compact });
    const sides = sidesOf(ff, pump, { ...from, edit, size, signal });
    try {
      await layOver(job, overlays, { size, end: framesUntil(size, total) }, signal);
      sides?.begin(job);
      await runExport(pump, {
        tick: () => {
          peak = Math.max(peak, ff.memoryBytes);
          onProgress?.(told(Math.min(1, us / total)));
        },
        isDone: () => ended && !(sides !== null && job.waits),
        hasPictures: () => us > 0,
      });
    } finally {
      pump.close();
      await sides?.close();
      job.close();
    }
  };

  try {
    gif = ff.openGif(output, size);
    await round((done) => done * SHARE);
    gif.colours();
    await round((done) => SHARE + done * (1 - SHARE));
    gif.finish(total);
    onProgress?.(1);
    return { memoryBytes: Math.max(peak, ff.memoryBytes), ...madeBy(from.inputs, null), lengthUs: total, sound: 'none', soundBy: null };
  } finally {
    letGo();
    gif?.close();
  }
}
