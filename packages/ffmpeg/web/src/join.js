// The pictures of a frame that is made of more than one, put together for the screen: what `join_held` and `cover_held` in
// native/pion_ffmpeg_web.c do with FFmpeg's, by the same `joinOf` and `oversOf`.

/** The colours that a canvas for pictures of `stream` is to have; `joined` files are all brought to those of BT.709. */
export const canvasSpace = (stream, joined) => (!joined && stream?.primaries === 12 ? 'display-p3' : 'srgb');

/** What all of them give; where one fails, the pictures of the others are closed. */
export async function allOf(pictures) {
  const made = await Promise.allSettled(pictures);
  const failed = made.find(({ status }) => status === 'rejected');
  if (failed === undefined) return made.map(({ value }) => value);
  for (const { value } of made) value?.close();
  throw failed.reason;
}

export class Joiner {
  ctx = null;

  /** `onGone`: the graphics card has gone, and with it what it held of any picture. */
  constructor({ width, height }, colorSpace, onGone = null) {
    Object.assign(this, { width, height, colorSpace, onGone });
  }

  /** What `draw(ctx)` draws, as an ImageBitmap. All of `pictures` are closed, whatever comes of it. */
  made(pictures, draw) {
    const { width, height, colorSpace } = this;
    try {
      if (this.ctx === null) {
        const canvas = new OffscreenCanvas(width, height);
        canvas.oncontextlost = this.onGone;
        this.ctx = canvas.getContext('2d', { alpha: false, colorSpace });
      }
      const { ctx } = this;
      if (ctx === null) throw new Error('no canvas');
      ctx.save();
      draw(ctx);
      ctx.restore();
      if (ctx.isContextLost?.()) throw new Error('the canvas has gone');
      return ctx.canvas.transferToImageBitmap();
    } catch (error) {
      this.ctx = null; // in whatever state it is
      throw Object.assign(new Error(`draw: ${error.message}`), { outside: 'draw' });
    } finally {
      for (const picture of pictures) picture?.close();
    }
  }

  /** `played` and the picture `beside` it (null for a colour), as `how` of `joinOf` says. */
  join(played, beside, { kind, from, isLater, share, edge, colour }) {
    const { width, height } = this;
    return this.made([played, beside], (ctx) => {
      const [goes, comes] = isLater ? [beside, played] : [played, beside];
      if (colour !== null || kind === 'dissolve') {
        ctx.drawImage(colour === null ? goes : played, 0, 0, width, height);
        ctx.globalAlpha = share / 256;
        if (colour === null) return ctx.drawImage(comes, 0, 0, width, height);
        const grey = Math.round(255 * colour);
        ctx.fillStyle = `rgb(${grey}, ${grey}, ${grey})`;
        return ctx.fillRect(0, 0, width, height);
      }
      const isAcross = from === 'top' || from === 'bottom';
      const rest = (isAcross ? height : width) - edge;
      const isLast = from === 'right' || from === 'bottom';
      const put = (picture, by) => ctx.drawImage(picture, isAcross ? 0 : by, isAcross ? by : 0, width, height);
      // The same places as in C: in a push the first or the last columns of the one that comes, in a wipe those of its own place.
      const at = isLast ? rest : 0;
      put(goes, kind === 'push' ? (isLast ? -edge : edge) : 0);
      ctx.beginPath();
      ctx.rect(isAcross ? 0 : at, isAcross ? at : 0, isAcross ? width : edge, isAcross ? edge : height);
      ctx.clip();
      put(comes, kind === 'push' ? (isLast ? rest : -rest) : 0);
    });
  }

  /** `played` with `over` on it, as `cover` of a job says. With `keep` neither is closed: they are to be put together again. */
  cover(played, over, { box: { left, top, width, height }, place = null, radius, opacity, light }, { keep = false } = {}) {
    return this.made(keep ? [] : [played, over], (ctx) => {
      ctx.drawImage(played, 0, 0, this.width, this.height);
      ctx.translate(left, top);
      let lay = (picture, much) => layAt(ctx, picture, place, radius, much);
      if (place === null) {
        ctx.beginPath();
        ctx.roundRect(0, 0, width, height, radius);
        ctx.clip();
        lay = (picture, much) => {
          ctx.globalAlpha = much;
          if (picture === null) ctx.fillRect(0, 0, width, height);
          else ctx.drawImage(picture, 0, 0, width, height);
        };
      }
      if (light === 1) return lay(over, opacity);
      // What lies below goes by all of it, and then it is added with the light that it has.
      lay(null, opacity);
      ctx.globalCompositeOperation = 'lighter';
      return lay(over, opacity * light);
    });
  }

  close() {
    if (this.ctx?.canvas) this.ctx.canvas.width = this.ctx.canvas.height = 0;
    this.ctx = null;
  }
}

/** The whole pixels between `from` and `to`, `[first, end, share]` of those that have as much of what lies there. */
const shares = (from, to) => [
  [Math.floor(from), Math.ceil(from), Math.ceil(from) - from], [Math.ceil(from), Math.floor(to), 1], [Math.floor(to), Math.ceil(to), to - Math.floor(to)],
].filter(([first, end]) => end > first);

/**
 * Lays as `much` of what `picture` has on `place` there, or of black without one, with round corners of `radius`. The edges may lie
 * between two pixels. No two browsers cut or fill there alike, some go by quarters of a pixel, on which nothing moves evenly: so all is
 * laid on whole pixels, each with its share, and only the corners are filled by the browser.
 */
function layAt(ctx, picture, { x, y, width, height }, radius, much) {
  const [columns, rows] = [shares(x, x + width), shares(y, y + height)];
  const put = ([left, right, across], [top, bottom, down]) => {
    if (right <= left || bottom <= top) return;
    ctx.globalAlpha = much * across * down;
    const at = [left, top, right - left, bottom - top];
    if (picture === null) ctx.fillRect(...at);
    else ctx.drawImage(picture, ...at, ...at);
  };
  if (radius === 0) return rows.forEach((row) => columns.forEach((column) => put(column, row)));
  // From where to where no corner is.
  const [[left, right], [top, bottom]] = [[x, width], [y, height]].map(([from, long]) => [Math.ceil(from + radius), Math.max(Math.ceil(from + radius), Math.floor(from + long - radius))]);
  for (const row of rows) put([left, right, 1], row);
  for (const [first, end, share] of columns) for (const column of [[first, Math.min(end, left), share], [Math.max(first, right), end, share]]) put(column, [top, bottom, 1]);
  ctx.save();
  ctx.beginPath();
  const all = [Math.floor(x), Math.floor(y), Math.ceil(x + width), Math.ceil(y + height)];
  for (const [from, to] of [[all[0], left], [right, all[2]]]) for (const [above, below] of [[all[1], top], [bottom, all[3]]]) ctx.rect(from, above, to - from, below - above);
  ctx.clip();
  ctx.beginPath();
  ctx.roundRect(x, y, width, height, radius);
  ctx.globalAlpha = much;
  ctx.fillStyle = picture === null ? 'black' : ctx.createPattern(picture, 'no-repeat');
  ctx.fill();
  ctx.restore();
}
