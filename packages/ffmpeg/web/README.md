# FFmpeg in the browser

[中文说明](README.zh.md)

FFmpeg built for WebAssembly and an engine on top of it: open a local file, show frames, cut, join and
adjust, export an MP4 or a GIF. Files stay on the device. The engine draws nothing; a page brings its own looks.

## Start

With [Node.js](https://nodejs.org) 20 or later:

```sh
mkdir cutter && cd cutter
npm install https://github.com/AFK-surf/pion-native/releases/download/ffmpeg_web-v0.3.19/ffmpeg-web-0.3.19.tgz
cp node_modules/ffmpeg-web/example/index.html .
node node_modules/ffmpeg-web/serve.mjs .
```

Open <http://localhost:8080> and choose a video: its first picture shows. **Play** plays it, **Cut out the middle** leaves out
the second of three thirds, and **Export MP4** gives a link to save the result. This is all of `index.html`:

```html
<!doctype html><meta charset="utf-8">
<input type="file" id="pick" accept="video/*"> <button id="play">Play</button>
<button id="cut">Cut out the middle</button> <button id="save">Export MP4</button>
<p id="say">Choose a video.</p> <canvas id="screen"></canvas>
<script type="module">
  import { Engine } from './node_modules/ffmpeg-web/src/engine.js';
  const [pick, play, cut, save, say, screen] = ['pick', 'play', 'cut', 'save', 'say', 'screen'].map((id) => document.getElementById(id));
  const engine = new Engine();
  let media, edit;
  const draw = (picture, atUs, { width, height } = picture) => {
    Object.assign(screen, { width, height }).getContext('2d').drawImage(picture, 0, 0);
    picture.close(); // else the memory for pictures runs out
  };
  const show = async (...parts) => {
    edit = { parts };
    say.textContent = `${(media.lengthUs(edit) / 1e6).toFixed(1)} seconds`;
    draw(await media.frame(0, { edit, maxWidth: 640 }));
  };
  pick.onchange = async () => {
    media = await engine.open(pick.files[0]);
    await show({ startUs: 0, endUs: media.durationUs });
  };
  play.onclick = () => media.play(edit, { maxWidth: 640, onPicture: draw }).done;
  cut.onclick = () => show({ startUs: 0, endUs: media.durationUs / 3 }, { startUs: (media.durationUs / 3) * 2, endUs: media.durationUs });
  save.onclick = async () => {
    const { file } = await media.export(edit, { onProgress: ({ progress }) => (say.textContent = `${Math.round(progress * 100)} %`) });
    say.innerHTML = `<a href="${URL.createObjectURL(file)}" download="cut.mp4">Save cut.mp4</a>`;
  };
  window.onunhandledrejection = ({ reason }) => (say.textContent = reason.message);
</script>
```

The download is 3.0 MB, and nothing else is fetched. With it done, a script that runs these commands and chooses a video has the first
picture about a second later, in Chrome on Linux and in Chrome and Safari on a Mac. Visitors of a page load 2.7 MB if its server compresses,
8.5 MB if not.

- **The package** comes from this repository's [releases](https://github.com/AFK-surf/pion-native/releases/tag/ffmpeg_web-v0.3.19), not from the npm registry. The `.zip` there
  holds the same files, for pages without npm: `src/` and `dist/` have to stay next to each other, on the page's own origin.
- **Where it runs**: browsers only allow what the engine needs on `https:` and on `localhost`, never in a file opened by a double
  click. No special headers are needed (no `COOP`, no `COEP`); a Content Security Policy needs `'wasm-unsafe-eval'` in `script-src`.
- **There are no types** for TypeScript yet.

### With Vite

The line in `index.html` becomes `import { Engine } from 'ffmpeg-web';`, and that is all: no settings.

```sh
npm install --save-dev vite
npx vite         # http://localhost:5173, instead of serve.mjs
npx vite build   # into dist/, for any web server
```

This was tried with Vite 8.4. **Vite 7 and older** say "The worker did not start." under `npx vite`, though not in what they
build, until a `vite.config.mjs` tells them to leave the package as it is:

```js
import { defineConfig } from 'vite';

export default defineConfig({
  optimizeDeps: { exclude: ['ffmpeg-web'] },
});
```

Other bundlers, webpack among them, have not been tried.

## Use

```js
import { Engine } from 'ffmpeg-web';

const engine = new Engine();
const media = await engine.open(file); // a File or Blob
const edit = {
  parts: [{ startUs: 0, endUs: 2e6 }, { startUs: 5e6, endUs: 9e6, speed: 2 }],
  brightness: 0.1,
};
const bitmap = await media.frame(1.5e6, { edit, maxWidth: 1280 });
const { file: mp4 } = await media.export(edit, { shortSide: 720, onProgress, signal });
const { file: gif } = await media.export(edit, { format: 'gif', longSide: 480, onProgress, signal });
```

| Call | Gives |
| --- | --- |
| `engine.load()` | `{ version, license }`; loads FFmpeg ahead of the first file |
| `engine.open(blob, { signal })` | a media: `durationUs`, `format`, `bitRate` (of the whole file), `video` (`width`, `height`, `fps`, `codec`, `bitRate`, 0 where the file does not say it, `decodable`) or null, `audio` (`codec`, `sampleRate`, `channels`, `decodable`) or null |
| `CLOCK` from `src/engine.js` | Save this number with a project's cuts. An absent value means 1. It changes only when the engine changes video or audio timing. With `CLOCK = 2`, when two or more MP4 video ranges show pictures, each starts where the movie's edit list puts it. Audio times are unchanged. |
| `media.times` | A `Blob` of `Float64` picture times in microseconds, earliest first. Read it with `new Float64Array(await media.times.arrayBuffer())`. Times can repeat. There are no range numbers. This is the input index on the current clock, before your cuts. When the index cannot give these times the value is `null`, even if `videoEdits` is present. In a truncated file the index may give only the times of the pictures up to the break. |
| `media.videoEdits` | For an MP4 with two or more video ranges that show pictures, one `{ startUs, previousFirstUs, firstUs, previousUntilUs }` per visible range in movie order, including repeats. Otherwise `[]`, with the old timing. Times are in microseconds. The current clock shares its origin with `media.times`. The two previous times use the old project's origin. These origins can differ if an earlier engine missed sound before the first picture when opening the file. `startUs` is the start of the range after any gap. Its first visible picture may come later, at `firstUs`. `previousFirstUs` always means the time of that picture in 0.3.11 and earlier. With signed composition offsets this can be negative. On that same clock, the last picture of the range stays on screen until `previousUntilUs` (exclusive). Look at subsequent ranges in movie order. In the first range with a strictly later picture, use the earliest such picture time. If there is none, `null` means to cover through the end. The comparison uses track ticks before rounding to microseconds. For a project saved on clock 1, use `previousFirstUs` and `firstUs` to find cuts at a boundary that moved. After saving on clock 2, leave those cuts alone. |
| `media.frame(atUs, { edit, maxWidth, maxHeight, quick })` | an `ImageBitmap` of the edited video at that time; a later call overtakes it, it then gives null. Moving a picture in the picture, its corners and its opacity decode nothing. While its size is dragged pass `quick: true`: the picture there is only stretched then, so ask once more without it at the end |
| `media.play(edit, { fromUs, maxWidth, maxHeight, sounds, onPicture, onState, takesOver, shiftUs, sameUntilUs })` | a `Playback`, see below; it ends the one before (or can crossfade from `takesOver` when it is playing) |
| `media.thumbnails(times, onPicture, { edit, maxWidth, maxHeight, signal })` | `onPicture({ index, atUs, bitmap })` for each time; where FFmpeg has to decode, the key picture before it |
| `media.peaks(count, { onProgress, signal })` | a `Float32Array`: the loudest of each stretch of the file across channels at 48 kHz, 0 to 1; `no-sound` where it has none |
| `media.denoise({ onProgress, signal })` | speech denoising via standalone `xiph/rnnoise` v0.1.1 Wasm (`dist/rnnoise.wasm`, BSD-3-Clause, lazy-loaded on first use): streams in 30 s chunks across up to 2 Web Workers (reverse-2 s warmup at the start, forward-2 s overlap at chunk seams, identical L/R mono dedup) directly into OPFS private storage (memory `Blob` fallback) as a cached 48 kHz PCM16 WAV `File`/`Blob` (or `null` where the file has no decodable sound). If the browser removes the cached WAV, the next request cleans the speech again from the source. The returned `File` cannot be read after `media.close()` |
| `media.loudness({ denoise, signal })` | integrated loudness of the file as output in LUFS (ITU-R BS.1770-4; dual-mono for mono files, float stereo downmix for multichannel), or `null` where it has no sound, is shorter than 0.4 s, or is silent; reuses `peaks()` when already measured, and measures the denoised track (cached separately) when `denoise: true` |
| `media.samples({ startUs, endUs, signal })` | a `Float32Array`: the sound of that stretch of the file, at most ten minutes, as what recognizes speech takes it: one channel, 16000 samples a second, silent where there is none; `no-sound` where the file has none, `incomplete` where it breaks off |
| `media.lengthUs(edit)` | how long the edited video is |
| `media.plan(edit, { shortSide, videoBitRate, sounds, overlays, copy })` | `width`, `height`, `lengthUs`, `bytes` (an estimate), `decodedBy` and `encodedBy` (`browser` or `ffmpeg`), `roomBytes`, `copy` (`{ possible: true, sound, bytes, reserveBytes, encodedUs, encodedBytes, patch? }` where `sound` is `'copy'`, `'encode'`, or `'none'`—for long containers without a full packet index, `plan` checks the cut heads and tails rather than scanning the whole middle, so deep interior damage or unbridgeable gaps may still cause `export` to re-encode sound and report `'encode'`—, `bytes` estimates the file size, including `encodedBytes` for new pictures. `reserveBytes` is a separate budget for the whole file allowing for encoders that overshoot their targets. It equals `bytes` if all pictures are copied. Neither guarantees a limit. An export may fit even with less space than the reserve. `encodedUs` is the microseconds of output timeline re-encoded around non-keyframe cuts or touched spans, 0 when all pictures copy verbatim, and `patch` is `true` when untouched GOPs copy verbatim around re-encoded modified spans; or `{ possible: false, because, sound, at? }`) |
| `media.export(edit, { shortSide, videoBitRate, sounds, overlays, copy, handle, onProgress, signal })` | `file`, `bytes`, `lengthUs`, `width`, `height`, `ms`, `copied`, `patch` (`true` when untouched GOPs were copied verbatim around re-encoded modified spans), `because` (why stream copy was not used, or `null` when copied), `sound` (`'copy'`, `'encode'`, or `'none'`, reflecting the actual audio path taken), `soundBy` (`'browser'`, `'ffmpeg'`, or `null` when sound is copied or absent), `encodedUs`, `decodedBy`, `encodedBy`, `storedIn`, `fellBack` (at what copying or a codec of the browser failed, so that another way was taken, or null), `release()`; one at a time. `copy` defaults to `'auto'` (stream-copies unchanged pictures, smart-cuts non-keyframe H.264/HEVC cuts by re-encoding only boundary GOP bridges, partially re-encodes modified spans such as `overlays`, PiP `over`, transitions `enter`, `zooms`, fades, or per-part filters when at most 60% of compatible 8-bit limited-range H.264/HEVC output is touched while copying untouched GOPs verbatim, smart-cuts untouched AAC-LC audio, and re-encodes only the audio track whenever `sounds`, volume changes, or partial-audio joins require new sound; truncated inputs without an index end and bad NAL lengths fail closed or fall back to re-encoding, while mid-packet payload corruption with intact NAL lengths is only caught on re-encode; `'never'` forces re-encoding, and in `plan` keeps the file from being read for it). Any export that re-encodes audio (including video-only transcodes or lowering volume) uses WebCodecs `AudioEncoder` (48 kHz stereo AAC-LC, with automatic FFmpeg AAC fallback) when supported, while untouched audio copies stay unchanged |
| `media.plan(edit, { format: 'gif', longSide, fps, … })`, `media.export(edit, { format: 'gif', longSide, fps, overlays, handle, onProgress, signal })` | the same for a GIF, see below |
| `engine.join({ 1: media, 2: another })` | several files as one, with all calls of a media but `peaks`, `denoise`, `loudness` and `samples`; see below |
| `media.close()`, `engine.close()` | what is used after that throws `closed` |

**Playing**: `onPicture(picture, atUs, { width, height })` gets each picture when it is due, an `ImageBitmap` or
a `VideoFrame`, and **has to `close()` it**, else the memory for pictures soon runs out. Both can be drawn on a
canvas. In Firefox it is always an `ImageBitmap`, since WebGPU there takes no `VideoFrame`.
The engine makes the sound, whose clock the pictures follow. Where making them cannot keep up, the sound
goes on and pictures are left out, but one still comes every half a second or so, and the last one is waited for at
the end, for two seconds at most. They can then be late: by a fifth to a third of a second where a device needs nine
times as long as the video has. If FFmpeg cannot decode fast enough, it can skip
to a nearby keyframe. At a cut it can start decoding the next part early so the previous picture spends less time
on screen after the sound changes.

Sound and pictures wait together only in these cases:

- there is no sound;
- not one picture of the video has come out;
- to keep **pictures about a second late at most**: the browser decodes more slowly than the video plays, and for two
  seconds there was no key picture to go on with. That happens with few key pictures, a single one, or open GOPs
  (pictures after a key picture that still need what came before it). Sound and pictures then stop until decoding has
  caught up, and the state is `waiting`.

A `Playback` has `pause()`, `resume()`, `stop()`, `positionUs`, `state` (`waiting`, `playing`, `paused`, `ended`,
`stopped`; `onState` hears of each change) and `done`, a promise of `ended` or `stopped`. Call `play` in a click:
until there was one, browsers keep a page silent and the state stays `waiting`.

**Changing the edit during playback.** Pass `takesOver: playback` to keep playing the old edit from its buffer
while the new one gets ready. Where the two agree, the engine can crossfade between them. Give the times in
microseconds on the edited video.

- `shiftUs` is the new time of the current content minus its old time. It defaults to zero. Cutting out a second
  before the playhead moves the rest a second earlier, so pass `-1_000_000`. Undoing that cut takes `1_000_000`.
- `sameUntilUs` is the first time **in the new edit** at which the two diverge from here on. By default they
  agree to the end. The old edit yields by this time. If it has already reached the cut, playback resumes
  at the cut in the new edit.

For example, `shorter` removes the interval `[aUs, bUs)` from the edited video.

```js
const how = playback.positionUs >= bUs ? { shiftUs: aUs - bUs } : { sameUntilUs: aUs };
playback = media.play(shorter, { takesOver: playback, ...how, onPicture });
```

There may be a brief pause when you cut out what is playing, or the new edit is still loading when the buffer
runs out or reaches the cut. A device may still play a short tail it has already received. While the new playback
is `waiting`, keep the latest change and apply it once it is `playing`. This saves work while dragging a slider.
Each playback reports pictures and times on its own timeline, even when some last pictures of the old one
arrive after the new one has started. The new `positionUs` includes the shift from the start.

`sounds` follow the timeline of the edit, so music can jump when time shifts. A moving playback determines the
start of its successor. Otherwise `fromUs` overrides the new position. When the current content itself changes
speed, use `fromUs` alone to start afresh.

Times are microseconds. Where there is an edit they are times of the edited video, else of the file.

**Where the pictures of a file begin later than its sound**, the first one is shown until then: in a frame, a
thumbnail, as it plays and in the export. The sound stays where it is. (Only playing gives up on a picture that
begins more than 30 s later, and then starts with the sound alone.)

**An edit is plain data**, so it can be kept, sent and undone as JSON. What it leaves out stays as it is:

| Field | Values |
| --- | --- |
| `parts` | `[{ startUs, endUs, speed, keepPitch }]` in playing order, `speed` 1/16 to 16; with `keepPitch: false` the pitch goes with the speed. A stretch may come more than once. If a cut falls inside a picture, the shorter side leaves it out when it takes less than half a frame there. This keeps a picture that a phone took a little early or late from flashing up at another frame rate or speed. Near the middle of a picture this can change one picture compared with 0.3.3. Where the parts continue in the same file the pictures keep their times |
| `rotate`, `flip` | quarter turns clockwise; then `true` swaps left and right |
| `aspect` | width / height of the result, 0.1 to 10; `null` is that of the turned picture. It alone, with `rotate`, decides the size of the result |
| `zoom`, `center` | 1 to 8; `{ x, y }`, 0 to 1 in the turned and flipped picture, moved as far as the edges need it |
| `tilt` | -45 to 45 degrees clockwise; zooms in so far that no corner is empty |
| `look` | `none`, `film`, `warm`, `cool`, `fade`, `mono`; the next two rows go on top |
| `brightness`, `warmth` | -1 to 1 |
| `contrast`, `saturation` | 0 to 2, 1 changes nothing |
| `volume` | 0 to 12 |
| `denoise` | `true` or `false` (default `false`); denoises the video's own speech track with RNNoise v0.1.1 (lazy-loaded `dist/rnnoise.wasm`) before volume, fades, and mixing; video pictures still stream-copy when unchanged |
| `fadeInUs`, `fadeOutUs` | at the start and end of the whole video, picture and sound |

**A part may have settings of its own**: `look`, `brightness`, `contrast`, `saturation`, `warmth`, `volume`,
`zoom`, `center` and `tilt` in a part stand in for those of the edit. `fadeInUs` and `fadeOutUs` in a part are
fades of that part, in the time of the edited video, on top of those of the whole. `aspect`, `rotate` and `flip`
are for the whole video only; in a part they are a `bad-edit`. The settings change with the first frame of the
part. Where they do, or where a part does not go on where the one before it ended in the file, a ramp of 5 ms on
both sides keeps the sound from clicking; it takes no time away. Other parts are joined as they are.

**Sounds under the video**, such as music: `sounds` is `[{ media, startUs, endUs, atUs, volume, fadeInUs, fadeOutUs, duck, speech, denoise }]`, at
most 100, the same for `play`, `plan` and `export`. `media` is an opened file with sound, `startUs` to `endUs` the stretch of it
to take (all of it, where they are left out), `atUs` when it begins in the edited video, `duck` (default `false`) whether to
lower this sound by 12 dB while speech is above -34 dBFS and hold until it stays below -37 dBFS (35 ms attack,
350 ms hold, 400 ms release; playback matches export wherever it starts), `speech` (default `false`) whether this sound
counts as speech alongside the video's own sound when deciding to duck (a sound cannot have both `duck` and `speech`), and
`denoise` (default `false`) whether to denoise this sound via RNNoise before mixing (denoising `media` first if not yet cached); all but `media` can be left out. They
may overlap and are added to the video's own sound, whose `volume` does not change them; the fades of the whole
video do. What lies beyond the end of the video is cut, so that `fadeOutUs` ends there. A video without sound gets some
that way. The sound of the export then has two channels at 48 kHz. An error of one of them has its number as `sound`:
`incomplete` too, where its file breaks off before the stretch ends (see below; what plays is silent from there on).
They are no part of the edit, since files are no plain data.

**What is too loud** is turned down to -3 dB, 5 ms before it comes and slowly up again after it, instead of being clipped:
where there are `sounds`, and where a `volume` is above 1. The sound of the export has two channels at 48 kHz then, while
unchanged pictures are still stream-copied (`plan` says `copy.possible: true, sound: 'encode'`). Without either the sound
is left as loud as it is.

**Images on the video**, such as titles: `overlays` is `[{ image, x, y, width, height, fromUs, untilUs }]`, at most 10,000, for
`plan` and `export`. `image` is an `ImageBitmap`, which stays the page's, or a `Blob` of an image file (a PNG), which takes far less
memory where there are hundreds, as with captions; where it lies is said in shares of the picture (0 to 1; it may
reach beyond the edges, which cut it) and when in the edited video, `untilUs` not included. Without these it covers all of
it, from beginning to end. A later one lies on top. An image that has exactly the pixels it covers is laid on as it is, so a
page draws a title for the `width` and `height` of `plan`, on edges that are whole pixels; others are made larger or
smaller. **The page shows the same images itself**, above the picture of `frame` and `play`: so one can be dragged without
a new picture for each step. The fades of the video do not change them. One of which nothing is seen, since it lies beside the picture
or begins behind the end, is left out. `enter`, `leave` and `move` say how one comes, goes and moves: see **Motion** below.

`turned(edit, quarters)` and `flipped(edit)` of `ffmpeg-web/edit.js` give the edit, parts included, whose picture
is turned or flipped as it is seen, for buttons that do so.

**Several files in one edit**: `engine.join` takes media by numbers that the page chooses, and `add(number, media)` of
what it gives brings in another one. Each needs a picture (`no-picture` otherwise). Closing it leaves the media open;
closing a media ends what uses it. These belong to it; `canvas` and `fit` may be used with a single file too:

| Field | Values |
| --- | --- |
| `canvas` | `{ width, height, fps }`, the size and the rate of the result in the place of the file's; `rotate`, `aspect` and `shortSide` come on top. Without it they are those of the file of the first part |
| `file` in a part | the number of the file it is from. Without `parts` it is all files by their numbers |
| `fit` in a part | how a picture of another shape gets in: `fill` (as without it) cuts off what is beyond, `whole` shows all of it between black bars, which are part of the picture for `zoom`, `center` and `tilt`, and `blur` is like `whole`, but with the same picture in the place of the bars, larger, out of focus and a little darker |

A higher frame rate than the canvas's loses pictures and a lower one has them repeated, by time. All colours become
BT.709, each file's by what it says itself; where FFmpeg encodes below 720 lines they are in BT.601, and marked so. The sound is stereo at 48 kHz; a part without any is silent for as long as
its picture, and where no file has sound the result has none. An `EngineError` that is about one of the files has
its number as `file`. Once a file is closed, what is made of it ends, except an export, and
edits that take something of it fail as `closed`; all others go on, `lengthUs` still answers, and `add` may give its
number to another file. `close` ends what is made of the files together, but not an export; they stay open.

**Transitions**: `enter` in a part says how it takes over from the one before, `{ kind, lengthUs, from }`; null, as without it,
is a cut. The first part cannot have one.

| Field | Values |
| --- | --- |
| `kind` | `dissolve`: one becomes the other; `black`, `white`: through that colour; `push`: the one that comes pushes the other out; `wipe`: it is uncovered, and neither moves |
| `lengthUs` | 0.1 to 3 s |
| `from` | the side that it comes from in a `push` or `wipe`: `right` (as without it), `left`, `top`, `bottom`; it changes nothing in the others |

- **How long the video is stays as it is, and so does the sound**, which is cut. A transition lies around its cut, half of it on either
  side. It takes no more than half of each of the two parts, and gets shorter where that is less: `entersOf(edit, { fpsNum, fpsDen })`
  of `ffmpeg-web/edit.js` says which frames each one really has, for whoever draws them.
- **Nothing that was cut out is seen in it.** Up to the cut the part that comes waits with its first picture, and from there on the one that
  goes stays with its last. What has the larger share of a frame is always the part that is played, together with its sound.
- The fades of the two parts at that cut (`fadeOutUs`, `fadeInUs`) do not count; those of the whole video do, also for the white in between.
- `frame`, `play` and `export` show them, `thumbnails` do not. Where a device is too slow for two pictures at a time
  the second one comes late, and the sound goes on; an export waits for each. On compatible 8-bit limited-range H.264/HEVC video with at most 60% touched, only the transition spans are re-encoded and untouched GOPs copy verbatim (`plan.copy` has `possible: true, patch: true`); otherwise it is not a copy (`plan` says `transition`).

**A picture in the picture**: `over` in an edit is a list of pieces of files that lie on the video, one after the other:

| Field | Values |
| --- | --- |
| `file`, `startUs`, `endUs`, `speed` | as in `parts`. `file` may be left out where there is only one |
| `atUs` | when it begins, in the time of the edited video |
| `box` | `{ x, y, width, height }`, where it lies, in shares of the result, inside of it. The piece is cut to that shape around its middle |
| `radius` | of its corners, in shares of the shorter side of the box: 0 (as without it) to 0.5 |
| `opacity` | 0 to 1 (as without it) |
| `enter`, `leave`, `move` | how it comes, goes and moves to another place: see **Motion** below |
| `look`, `zoom`, `center`, `tilt` and the others that a part can have | of the piece alone. What is left out changes nothing, whatever the edit has |

- **It changes neither how long the video is nor its sound**: what goes on beyond the end is cut off there, and the piece is
  silent. Two at the same time are a `bad-edit`.
- It lies on top of transitions and under the images of an export (`overlays`). The fades of the whole video darken it too; `rotate` and `flip` of the whole
  do not turn it.
- `frame`, `play` and `export` show it, `thumbnails` do not. A device too slow for two pictures at a time
  shows an older one, or none, and the sound goes on; an export waits for each. On compatible 8-bit limited-range H.264/HEVC video with at most 60% touched, only the `over` spans are re-encoded and untouched GOPs copy verbatim (`plan.copy` has `possible: true, patch: true`); otherwise it is not a copy (`plan` says `over`).
- `overBox(box, { width, height })` from `ffmpeg-web/edit.js` says which pixels of the result it covers.

**Motion**: an image of `overlays`, and a picture in the picture, may come, go, and move to another place. Three fields of it say
so, the same in both; each is null, as without it, where there is none:

| Field | Values |
| --- | --- |
| `enter` | how it comes, `{ kind, durUs }`. `fade`: out of nothing; `slide`: the same, from a little below its place; `pop`: from 0.6 of its size, and 3.4% too large for a moment. It takes `durUs`, 350,000 as without it |
| `leave` | how it goes: the same backwards, only that `pop` just gets smaller. Without `durUs` it takes 0.7 of the time of `enter`, or of 350,000 where it has none |
| `move` | `{ x, y, width, height, easeUs, go, back }`, its other place: it sets out once it has come, stays there, and is back before it goes. Either way takes `easeUs`, 600,000 as without it. With `go: false` it begins there, with `back: false` it ends there |

- **All of that lies within the time that it is there**, and takes less where this is short: `motionDurs(item)` from `ffmpeg-web` says
  how long each takes in the end, `{ dur, enterUs, leaveUs, easeUs }`.
- **It looks even**: neither its place nor its size goes by whole pixels on the way. While it rests it lies on whole ones, those that it
  covers without a motion.
- **An image that moves is given once**, as large as it is while it rests: `wholeBox(box, { width, height })` from `ffmpeg-web` says which
  pixels a box covers, `{ left, top, width, height }`. With a `move` it is as wide as the wider and as high as the higher of its two places.
  What lies beyond an edge of the picture belongs to it, since that may come in. Its other sizes are all made of this one. An image
  that only fades is given as ever.
- **It may be cut in two while it rests**, as when the video is cut there, and no picture changes: the first half has `leave: null` and
  `back: false`, the second one `enter: null` and `go: false`, and both have the times that `motionDurs` said before. Where a half of
  a picture in the picture has nothing left, `enter: { kind: 'pop', durUs: 0 }` keeps its picture exactly where that of the other half is.
- `motionAt(item, atUs, { width, height })` from `ffmpeg-web` says where it is at that time in a picture of that size, by the very numbers of
  the pictures: `{ visible, opacity, x, y, width, height, scale, reveal }`, in pixels. So a page shows the images itself while a video
  plays. `item` is one of `overlays`, with its `fromUs` and `untilUs`; a picture in the picture is one with its `box`, `{ ...box, fromUs, untilUs, enter, leave, move }`, and at rest it lies where `overBox`
  says, up to a pixel beside that. A text that a page shows letter by letter has `enter: { kind: 'type', durUs }` there, and `reveal` says how much of it is seen, 0 to 1;
  in an export that kind is a `bad-edit`.

**Zooms**: `zooms` in an edit is a list of times at which the picture is seen from nearer by, as of a button that is clicked in the
film of a screen:

| Field | Values |
| --- | --- |
| `fromUs`, `untilUs` | from when until when, in the time of the edited video; getting there and back again lies within it |
| `x`, `y`, `width` | the piece of the result that is then as large as all of it: where it begins, from the left and from the top, and how wide it is, in shares of the result. `width` is 0.25 (four times as large) to 1. It is as high in shares as it is wide, so that it has the shape of the result |
| `easeUs` | how long it takes to get there, and as long again to get back: 600,000 as without it, never more than a third of the zoom. With 0 it is there at once |

- **It looks even**: it sets out and arrives slowly, and from picture to picture it grows by so many times, not by so many pixels. Where one
  ends as the next one begins (less than 1 ms apart), the picture goes straight from piece to piece, and all of it is not seen
  in between. Two at the same time are a `bad-edit`; a piece that reaches beyond an edge is moved in, and one that is too small is made larger.
- **It comes last**: the picture is cut out, turned and tilted by then, has its bars or the blurred picture behind it, and may be in the middle of
  a transition. A picture in the picture and the images of an export (`overlays`) are not part of it and stay as they are.
- **The pixels come from the file**, not from the smaller result: a film of 3840x2160, seen twice as large in 1920x1080, is as sharp as
  without a zoom.
- `frame`, `play`, `thumbnails` and `export` show it, a GIF too. On compatible 8-bit limited-range H.264/HEVC video with at most 60% touched, only the
  zoomed spans are re-encoded and untouched GOPs copy verbatim (`plan.copy` has `possible: true, patch: true`); otherwise it is not a copy (`plan` says `changed`).
  `turned` and `flipped` take the pieces along.
- `viewAt(zooms, atUs)` from `ffmpeg-web` says what is seen at that time, as `{ x, y, width }`: by the very numbers of the pictures,
  for what a page draws beside them.

**Covers**: `covers` in an edit is a list of what nobody is to recognise in a file, a face or a telephone number:

| Field | Values |
| --- | --- |
| `file` | which one it lies on, as in `parts`. It may be left out where there is only one |
| `startUs`, `endUs` | from when until when, in the time of that file, `endUs` not included |
| `x`, `y`, `width`, `height` | where it lies, in shares of the upright picture of the file: as that is by itself, before an edit cuts, turns or moves it |
| `shape` | `box` (as without it) or `round`: the ellipse that fits into it |
| `look` | `blocks` (as without it), each the mean of what is there; `blur`: out of focus; `plain`: all of it `colour` |
| `strength` | 1, 2 (as without it) or 3: how large the blocks are, or how far the blur reaches |
| `colour` | that of a `plain` one, `#000000` as without it |

- **They belong to the file, not to the edited video.** However it is cut, put in order or sped up, what is covered is so wherever that
  moment of the file is seen: in a transition, in a picture in the picture, in the blurred picture in the place of bars, in a still.
- **First covered, then everything else**, zooms too: seen from nearer by, a cover grows with what it lies on, and nothing comes out at its edges.
- **Rather too much than too little.** A picture is covered for as long as it is on screen, if a cover holds for any part of that. The first
  one of a film is there from the start on, also where the sound begins before it. A cover takes in each pixel of which it has any
  part, a box up to three more on each side, since pictures have their colours by twos, and a `round` one ends within one pixel. Nothing shows through,
  also where it meets an edge of the picture: there a blur goes on with the outermost row or column.
- The strengths go by the size of the picture and by that of the cover, by whichever is more: so small a text is gone, and so is a face that fills the picture.
  Where some lie on each other, the last one of the list is on top.
- `frame`, `play`, `thumbnails` and `export` show them, a GIF too. No packet with a covered picture is copied: on compatible 8-bit limited-range H.264/HEVC video with at most 60% touched,
  only the covered spans are re-encoded and untouched GOPs copy verbatim (`plan.copy` has `possible: true, patch: true`); otherwise it is not a copy (`plan` says
  `changed`). Without covers in what the parts show, all is as if there were none.
- `coverRect(cover, width, height)` from `ffmpeg-web` says which pixels of the upright picture of that size it takes in (`{ x0, y0, x1, y1, width, height }`),
  `coverContains(cover, width, height, x, y)` whether it takes in one of them, `coverStrength(cover, width, height)` how large its blocks are at least and how far its blur
  reaches (`{ block, sigma }`), and `coverGrid(cover, width, height)` where the blocks meet (`xs`, `ys`): by the very numbers of the pictures, for what a page draws beside them.

**Errors** are `EngineError`s with a `reason`: `cancelled`, `closed` (the file or the engine), `busy` (an export is
not done yet), `not-a-video`, `no-decoder`, `no-picture` (the file has none, or none that is whole), `no-sound` (likewise), `bad-edit`,
`no-space`, `file-gone`, `incomplete` (see below), `out-of-memory`, `failed`. An edit with a field, a number or a type that is not in the
tables is a `bad-edit`; nothing is guessed.

If the server returns an HTTP error when loading `ffmpeg-core.wasm`, the engine reports `failed` with the status in the message
and leaves it to the page to try again. If the connection breaks during the download, the engine tries once more.
A second interruption also gives `failed`.

**A GIF** shows everything an MP4 of the edit would, transitions, pictures in the picture, motion, zooms and covers too, without the sound (`sounds` may be given and are left out), and begins
anew for ever. `longSide` is that of the picture, 16 to 1080, 480 where it is left out; none gets larger than the edited video. `fps` is 1 to 50, or
12. `shortSide`, `videoBitRate` and `copy` belong to an MP4 and are a `bad-edit` here, as `longSide` and `fps` are there; `FORMATS` in
`ffmpeg-web` lists what this engine can make. `encodedBy` is always `ffmpeg` and `copied` false. How large a GIF gets depends on what
moves in it, so `plan` has null for `bytes`; instead `onProgress({ progress, bytes })` says how much is written so far. That is
nothing for nearly half of the time: all pictures share 256 colours, which FFmpeg looks for in the whole video before it writes the first picture.
The times of a GIF are hundredths of a second, so its pictures stay for 8 or 9 of them at 12 a second; the sum does not
run away from the video, and its length is right to a hundredth. A video too short for a picture has one all the same. Only one picture is in memory at a time, however long the
video is, and how often each colour was there: the first 65,536 colours are counted one by one, and of later ones those that differ in
the last bit alone count as one, so that this takes about 120 MB at the very most, for a video of nothing but noise. The file goes where an MP4 would.

Reducing the frame rate can skip a brief picture even at a cut. For example, at 12 fps the first two pictures of a
30 fps video both start closest to frame zero. The GIF shows the second one there. A still from `media.frame(0)` at the
original rate shows the first.

The engine scales the pictures and uses 4:2:0 colour before choosing the palette. This can soften sharp colour edges
and change the file size, especially on graphics with flat colours. The GIF tests compare size and RGB PSNR with
`ffmpeg` given the **same scaled 4:2:0 pictures**. Their 5% size and 0.3 dB quality tolerances apply to that step.
Starting both conversions from the original video can give larger differences.

**Files that break off**, as after a download that did not end: `media.missing` is null for one that is whole, else
`{ fromUs, lengthUs }`.

- **MP4 and MOV with an index** say at once from when on something is missing, `fromUs`: where picture or sound ends
  first. That is then `durationUs`, and all else goes on with what is there; `lengthUs` is how long the whole was.
- **MP4 in fragments** is the same, but `lengthUs` is null: it does not say how long the whole was. A copy of it can go on
  for up to about a second longer, with pictures and no sound.
- **MKV and WebM** only say that something is missing, and `fromUs` is null (without a length of its own, such a file is
  as long as what is there, and `fromUs` says so). An export that gets to the gap fails as `incomplete` and leaves
  nothing, with the time in the file as `atUs` of the error. Up to then all is there: an export that ends at `atUs` goes
  well. Every error of a file that could not be read on has that time.
- **What cannot be opened**: MP4 and MOV with the index at the end of the file, which is then gone or not whole; and a
  file that breaks off before its first picture or sound. That is `incomplete` too.
- **What cannot be told**: a transport stream does not say how long it was, and is taken for a shorter one.

Damage in the middle of a file is none of this.

**How large an export gets**: `videoBitRate` is what the encoder of the picture aims at on average, in bits per
second, 1000 to 1e9; more than that comes out where a short or restless picture needs it. It is meant for H.264; where
FFmpeg has to encode, as MPEG-4 Part 2, twice as much is used. Without it, it is a tenth of a bit per pixel and at
least 400 kbit/s, whatever the source has. The sound adds 160 kbit/s. Where it asks for more than the H.264 encoder
of the browser takes (Chrome took 100 Mbit/s and not 300), the export becomes MPEG-4 Part 2. `encodedBy` of `plan`
says so before, unless the browser only finds out as it encodes (Chrome with 370 Mbit/s): that of the export is right.

**Where an export goes**: to `handle` (from `showSaveFilePicker`) when one is given, else to the origin's
private storage on disk (the `pion-ffmpeg` storage bucket where available, otherwise the default
bucket), else to memory, there with at most 1 GiB. `file` is on disk in the first two
cases. The engine checks the size and reads the first and last bytes of a private file before it returns it.
If the file has disappeared or cannot be read, the export fails with `reason: 'file-gone'` and `outside: 'storage'`.
**The engine keeps the last successful private export until the next one succeeds**, `release()` is called or
the page is gone. A failed or cancelled export leaves the previous file alone. The browser can clear site data
at any time, so save a copy before leaving the page. If the site data is cleared, discard old private files
without reading them again. Reading a stale file can cause older Chromium versions to lose new files too.
Call `release()` when done to free the space. After an export
into a `handle` failed or was cancelled, a file that the person has just named may be left with 0 bytes: the
picker makes it. The engine cannot tell it from one that was there before, so the page removes it if it is
still empty.

## How it works

FFmpeg reads and writes the containers and runs the filters. WebCodecs decodes the
picture and encodes it as H.264 where the browser can; `src/codecs.js` asks it for the very stream.
Where it cannot, or fails on the way, FFmpeg takes over. **Its MPEG-4 Part 2 pictures play in desktop
players but not in browsers**: this build has no H.264 encoder, since x264 is GPL. `encodedBy` tells
which one it was. MPEG-4 Part 2 divides a second into at most 65535 parts, so a film whose average rate is something like
3712500/148211 gets the nearest rate that fits, 19012/759; frames are filled by time, so nothing drifts by that.
Whenever an export re-encodes audio (including video-only transcodes or lowering
volume, not only `sounds` or `volume` above 1), WebCodecs `AudioEncoder` (`src/sound-encoder.js`)
encodes 48 kHz stereo AAC-LC where the browser supports it (mono or 44.1 kHz sources become 48 kHz
stereo), falling back to FFmpeg's `aac` (`twoloop`); `soundBy` tells which one it was, and untouched
audio copies remain byte-identical.

**Colours**: pictures come out as 8-bit BT.601 or BT.709 with the primaries that the file names, BT.709 where it
names none. HDR (HLG and PQ) is brought down to BT.709, for the screen and the export alike.
Where FFmpeg does that, it is as bright as browsers show such a film on a plain screen: SDR's white (203 cd/m²) comes out at
half of full light, 187 of 255, which leaves room for what is brighter, up to 1000 cd/m². Colours outside the screen's gamut
come out somewhat paler than in browsers, which cut them off, and those too bright for it slightly darker.

An export names its colours twice, in the box of the MP4 and in the headers of its pictures, since players do not listen to the
same: Safari goes by the box alone, Firefox and Chrome on a Mac by the headers alone, Chrome elsewhere by the headers first.
Pictures made anew beside copied ones say what the headers of these say, so that no colour changes at a cut. So a film in BT.601
whose headers say nothing, which Firefox shows wrong, is as wrong there once it was copied; `copy: 'never'` puts that right.

**Which way it goes** depends on the browser and on what the system can decode; `media.plan` says it for a file.
These were tried on `test/smoke.html`:

| | Chrome 158, 159 | Safari 27.2 | Firefox 162 (Linux) |
|---|---|---|---|
| H.264, VP9 | browser | browser | browser; FFmpeg for what is not in BT.709 (without a name: below 720 lines), since Firefox makes RGB by colours it guesses, and for pictures made anew beside copied ones |
| HEVC | browser on a Mac | browser | FFmpeg |
| MPEG-4 Part 2 | FFmpeg | FFmpeg | FFmpeg |
| HDR in HEVC | browser on a Mac | browser, with 8 bits: up to 7 of 255 off | FFmpeg |
| HDR in VP9 | browser | FFmpeg: the pictures of the browser have no format | FFmpeg: those of the browser are 8-bit RGB, with bands |
| encoding as H.264 | browser | browser | browser, in the Baseline profile: in the others it puts pictures out of order |

**Safari** can do all of it. Installing from the package, showing a picture, cutting and exporting were done in Safari 27.2 on a
Mac. Playing was tried with clicks of the mouse in the WebKit of macOS 27.2.1 and 27.3, which Safari is made of, not in a window of
Safari itself: about 29 of the 30 pictures a second of the example's 1920x1080 clip, on Macs busy with other work. 4K was not tried there.

No phone or tablet has been tried yet, nor Chrome on Windows.

**How long it takes**: one minute of 1920x1080 at 30 pictures a second (H.264 with AAC) with more saturation, measured once
by `bench/bench.mjs` in Chrome 159 on an Apple M5 Pro that was busy with other work:

| | time | memory over what the browser had before |
|---|---|---|
| decoded and encoded by the browser | 12 s | 430 MiB |
| both by FFmpeg | 132 s | 281 MiB |

**Playing goes by the clock of the sound.** Without a click, or where there is no device for the sound, Firefox
keeps that clock still, and the playback stays `waiting` until it is stopped.

**The graphics card**: frames, thumbnails and what plays are drawn with WebGL 2 from the picture of the browser's
decoder (`src/card.js`), without a copy into FFmpeg's memory. Exports where every part scales, tilts or blurs behind (when the
browser decodes and encodes, outside Firefox, and without HDR or layered picture-in-picture) also draw on the graphics
card and read back planar studio-range I420 via double-buffered PBOs for `VideoEncoder`; exports where any part keeps the source
pixel dimensions (including zooms at source size) stay on FFmpeg's filters so 4:2:0 fine colour stays sharp. Both come out the same, but for rounding,
sharp edges where the size changes, and super-white or out-of-gamut grade values (which the card clips to display gamut
as players do, whereas FFmpeg's filters keep them until display): the place, the fades, the moving overlay weights and
the colour filter tables (`colourTables`) come from the same rules (`src/edit.js`), matching FFmpeg's `lutyuv` tables
byte for byte. The card also changes the primaries of joined files (P3, BT.2020, BT.601's of Europe) to those of BT.709,
by the numbers of the bridge (`to_primaries`). HDR that the browser gives without a format, as on a Mac, is brought down
by a canvas of the browser, from which an export gets it too; the card draws that for preview and playback. FFmpeg's
filters make the pictures where FFmpeg decodes, for HDR in a format (and all HDR exports), for software-decoded 10/12-bit
video, for a single file with the primaries of BT.2020 or BT.601's Europe, without WebGL 2 or with one that is slow or
that the processor stands in for, and from the moment on at which the card fails.
`prefer: { draw: 'ffmpeg' }` always takes them, and `draw: 'card'` takes any WebGL 2 (including unscaled exports). At
most three pictures wait for the card in preview/playback: what is asked of one that is slower than the video would pile
up in memory without end. While it has these, no other is asked for, and those that are late by then are left out.

Single pictures, playback and exports run in separate workers. On phones, tablets, low-memory devices (`deviceMemory <= 4`),
and primary coarse-pointer touch devices (resizing or scaling a desktop window does not change this mode),
when playback and single pictures take turns, they can use the same worker and its open files.
With the browser's decoder this saves reopening the film for the first picture after stopping.
Playback can reuse the canvas while the last still finishes. Its textures are then released.
An idle worker that holds FFmpeg's decoded pictures is released before playback. Exports still release both idle workers.

**Memory of single pictures**: the browser's decoder, and the pictures that it gives ahead for the next ones asked for, can
take a hundred megabytes. They are let go one second after the last picture, and at once when something plays or is exported.
The next picture has to be decoded from the keyframe before it, so it comes some 10 to 120 ms later.

A file that does not say how long it is, as browsers record them, is read once as a whole by `open`, without
decoding it, for the last time it holds.

`native/pion_ffmpeg_web.c` includes the bridge of the native package unchanged, so `Reader` in `src/ffmpeg.js`
has the options, times and error codes of the Pion package. The browser reads ASF (WMV and WMA) but cannot write it.
Only the native package has `Reader::read_sound`, which reads past pictures to the next sound.

**Damaged files**: a packet that cannot be decoded costs its own picture or sound, and the work goes on; a file
that cannot be read any more is `file-gone`. Where the size of the picture, or the rate or channels of the sound,
change on the way, all of it is brought to those of the beginning.

**Known limits**

- A long silence in the sound of a file, where it has no packets at all, is made in memory as one piece, as long as it is
  in the edit (at half the speed twice as long): 30 minutes take about 1 GB, 60 minutes about 2 GB, and more than that can
  end as `out-of-memory`.
- An edit in which every part fades (`fadeInUs`, `fadeOutUs`) fails with more than about 500 parts: each fade is a
  filter, and their number is bounded.

## Building it yourself

In a checkout of the repository, with curl, tar, xz, patch, make and Python 3:

```sh
sh build.sh          # downloads emscripten and FFmpeg (pinned, checksummed), builds dist/
python3 pack.py out  # what a release holds: the .tgz, the .zip and their checksums
node serve.mjs       # http://localhost:8080, a bare test page
node --test test/*.test.mjs                      # needs Chrome, ffmpeg and ffprobe
sh ../../../scripts/web-check.sh                 # the same for the last commit, in minutes, and in WebKit on a Mac
node test/install.mjs video.mp4 --package out/ffmpeg-web-*.tgz   # does what "Start" says, in Chrome
node bench/bench.mjs video.mp4 60 both           # size, load time, export time, memory
node bench/steps.mjs ../older-web                # whether exports got slower since that version
```

## Licence

The code of this package is MIT (`LICENSE`). **`dist/ffmpeg-core.wasm` contains FFmpeg, under the LGPL 2.1 or later**
(`dist/licenses/ffmpeg-LGPL-2.1.txt`): `build.sh` configures it without `--enable-gpl` and without outside libraries. The other
files in `dist/licenses/` are those of what emscripten adds.

A page that ships `dist/` has to say that it uses FFmpeg under the LGPL, bring the text of that licence along, and say where
the source is, so that anybody can build a changed FFmpeg and put it in the place of this one:

- FFmpeg itself: <https://ffmpeg.org/releases/ffmpeg-8.1.4.tar.xz>, also beside the package in its [release](https://github.com/AFK-surf/pion-native/releases/tag/ffmpeg_web-v0.3.19).
- What is changed in it: `patches/`, each with the files, the date, the reason and the exact version of FFmpeg.
- The rest of what `ffmpeg-core.wasm` is made of, and how: `build.sh` and `native/` at the [tag of the release](https://github.com/AFK-surf/pion-native/tree/ffmpeg_web-v0.3.19/packages/ffmpeg/web).
