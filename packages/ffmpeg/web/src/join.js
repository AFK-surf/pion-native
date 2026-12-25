// The two pictures of a frame in a transition, put together for the screen: what `join_held` in
// native/pion_ffmpeg_web.c does with FFmpeg's, by the same `joinOf`.

/** The colours that a canvas for pictures of `stream` is to have; `joined` files are all brought to those of BT.709. */
export const canvasSpace = (stream, joined) => (!joined && stream?.primaries === 12 ? 'display-p3' : 'srgb');

export class Joiner {
  ctx = null;

  constructor({ width, height }, colorSpace) {
    Object.assign(this, { width, height, colorSpace });
  }

  /** An ImageBitmap of `played` and the picture `beside` it (null for a colour), as `how` of `joinOf` says. Both are closed. */
  join(played, beside, { kind, from, isLater, share, edge, colour }) {
    const { width, height, colorSpace } = this;
    try {
      this.ctx ??= new OffscreenCanvas(width, height).getContext('2d', { alpha: false, colorSpace });
      const { ctx } = this;
      if (ctx === null) throw new Error('no canvas');
      const [goes, comes] = isLater ? [beside, played] : [played, beside];
      if (colour !== null || kind === 'dissolve') {
        ctx.drawImage(colour === null ? goes : played, 0, 0, width, height);
        ctx.globalAlpha = share / 256;
        if (colour === null) ctx.drawImage(comes, 0, 0, width, height);
        else {
          const grey = Math.round(255 * colour);
          ctx.fillStyle = `rgb(${grey}, ${grey}, ${grey})`;
          ctx.fillRect(0, 0, width, height);
        }
        ctx.globalAlpha = 1;
      } else {
        const isAcross = from === 'top' || from === 'bottom';
        const rest = (isAcross ? height : width) - edge;
        const isLast = from === 'right' || from === 'bottom';
        const put = (picture, by) => ctx.drawImage(picture, isAcross ? 0 : by, isAcross ? by : 0, width, height);
        // The same places as in C: in a push the first or the last columns of the one that comes, in a wipe those of its own place.
        const at = isLast ? rest : 0;
        put(goes, kind === 'push' ? (isLast ? -edge : edge) : 0);
        ctx.save();
        ctx.beginPath();
        ctx.rect(isAcross ? 0 : at, isAcross ? at : 0, isAcross ? width : edge, isAcross ? edge : height);
        ctx.clip();
        put(comes, kind === 'push' ? (isLast ? rest : -rest) : 0);
        ctx.restore();
      }
      if (ctx.isContextLost?.()) throw new Error('the canvas has gone');
      return ctx.canvas.transferToImageBitmap();
    } catch (error) {
      throw Object.assign(new Error(`draw: ${error.message}`), { outside: 'draw' });
    } finally {
      played.close();
      beside?.close();
    }
  }
}
