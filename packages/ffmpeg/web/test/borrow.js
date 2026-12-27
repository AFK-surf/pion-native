// A screen worker used for playback, with a still waiting for its turn when the loan starts.
import { Preview } from '../src/preview.js';
import '../src/worker.js';

const { picture, make, releaseGpu } = Preview.prototype;
let preview, release, phase, resumed, released = false;

Preview.prototype.picture = function (what) {
  if (preview) {
    this.turn = new Promise((resolve) => { release = resolve; });
    postMessage({ queued: true });
  }
  preview = this;
  return picture.call(this, what);
};
Preview.prototype.make = function (what) {
  if (release) resumed = phase;
  return make.call(this, what);
};
Preview.prototype.releaseGpu = function () {
  releaseGpu.call(this);
  if (this.isResting && !this.painter?.texture) released = true;
};

let interrupt = false;
const dispatch = onmessage;
onmessage = async (event) => {
  const { op, moving } = event.data;
  if (op === 'interrupt') { interrupt = true; return; }
  if (op === 'check') return postMessage({ checked: true, resumed, released, closed: preview.job === null });
  if (op === 'cancel') phase = 'stopping';
  if (op === 'play') {
    phase = 'starting';
    const done = dispatch(event);
    if (interrupt) {
      interrupt = false;
      dispatch({ data: { op: 'cancel', target: event.data.id } });
    }
    release?.(); // the previous still has finished, the film is about to start
    await done;
    phase = 'over';
  } else if (op === 'playhead' && moving) {
    phase = 'moving';
    await dispatch(event);
    phase = 'after the tick';
  } else {
    await dispatch(event);
  }
};
