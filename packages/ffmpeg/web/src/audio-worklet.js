// AudioWorkletProcessor that receives decoded PCM chunks straight from the player worker over a MessagePort,
// bypassing the main thread so UI work or high-speed playback never stalls the sound.

class PionFfmpegSound extends AudioWorkletProcessor {
  queue = [];
  gen = 0;
  playing = false;
  originFrame = 0;
  workerPort = null;

  constructor() {
    super();
    this.port.onmessage = ({ data }) => {
      if (data.op === 'attach') {
        if (this.workerPort) {
          this.workerPort.onmessage = null;
          this.workerPort.close();
        }
        this.workerPort = data.port;
        this.gen = data.gen;
        this.queue = [];
        this.playing = false;
        this.workerPort.onmessage = ({ data: msg }) => {
          if (msg.gen === this.gen && msg.channels?.length > 0 && msg.channels[0].length > 0) {
            this.queue.push({ channels: msg.channels, at: msg.at, len: msg.channels[0].length });
          }
        };
      } else if (data.op === 'go') {
        if (data.gen === this.gen) {
          this.originFrame = data.originFrame;
          this.playing = true;
        }
      } else if (data.op === 'halt') {
        if (data.gen === this.gen) this.playing = false;
      } else if (data.op === 'reset') {
        if (data.gen === undefined || data.gen === this.gen) {
          this.queue = [];
          this.playing = false;
        }
      }
    };
  }

  process(_inputs, outputs) {
    const out = outputs[0];
    if (!this.playing || !out || out.length === 0 || this.queue.length === 0) return true;
    const n = out[0].length;
    const wantStart = currentFrame - this.originFrame;
    const wantEnd = wantStart + n;
    while (this.queue.length > 0) {
      const chunk = this.queue[0];
      const chunkEnd = chunk.at + chunk.len;
      if (chunkEnd <= wantStart) {
        this.queue.shift();
        continue;
      }
      if (chunk.at >= wantEnd) break;
      const lo = chunk.at > wantStart ? chunk.at : wantStart;
      const hi = chunkEnd < wantEnd ? chunkEnd : wantEnd;
      const srcOff = lo - chunk.at;
      const dstOff = lo - wantStart;
      const count = hi - lo;
      const srcChs = chunk.channels;
      for (let ch = 0; ch < out.length; ch++) {
        const src = srcChs[ch < srcChs.length ? ch : 0];
        out[ch].set(src.subarray(srcOff, srcOff + count), dstOff);
      }
      if (chunkEnd <= wantEnd) this.queue.shift();
      else break;
    }
    return true;
  }
}

registerProcessor('pion-ffmpeg-sound', PionFfmpegSound);
