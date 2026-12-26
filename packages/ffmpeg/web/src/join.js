// The pictures of a frame that is made of more than one, put together for the screen: what `join_held` and `cover_held` in
// native/pion_ffmpeg_web.c do with FFmpeg's, by the same `joinOf` and `oversOf`.

/** The colours that a canvas for pictures of `stream` is to have; `joined` files are all brought to those of BT.709. */
export const canvasSpace = (stream, joined) => (!joined && stream?.primaries === 12 ? 'display-p3' : 'srgb');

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
  cover(played, over, { box: { left, top, width, height }, radius, opacity, light }, { keep = false } = {}) {
    return this.made(keep ? [] : [played, over], (ctx) => {
      ctx.drawImage(played, 0, 0, this.width, this.height);
      ctx.beginPath();
      ctx.roundRect(left, top, width, height, radius);
      ctx.clip();
      ctx.globalAlpha = opacity;
      if (light < 1) {
        // What lies below goes by all of it, and then it is added with the light that it has.
        ctx.fillStyle = 'black';
        ctx.fillRect(left, top, width, height);
        ctx.globalCompositeOperation = 'lighter';
        ctx.globalAlpha = opacity * light;
      }
      ctx.drawImage(over, left, top, width, height);
    });
  }
}
