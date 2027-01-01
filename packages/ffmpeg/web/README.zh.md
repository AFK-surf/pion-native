# 浏览器里的 FFmpeg

[English](README.md)

把 FFmpeg 编译成 WebAssembly（浏览器能直接运行的二进制程序），再加上一个引擎：打开本地文件、显示画面、剪辑、拼接、调整、导出 MP4 或 GIF 动图。文件不离开用户的设备。引擎不带任何界面，长什么样由网页自己决定。

## 开始

需要 [Node.js](https://nodejs.org) 20 或更高版本：

```sh
mkdir cutter && cd cutter
npm install https://github.com/AFK-surf/pion-native/releases/download/ffmpeg_web-v0.3.18/ffmpeg-web-0.3.18.tgz
cp node_modules/ffmpeg-web/example/index.html .
node node_modules/ffmpeg-web/serve.mjs .
```

打开 <http://localhost:8080>，选一个视频，就会看到它的第一张画面。**Play** 播放，**Cut out the middle** 剪掉中间三分之一，**Export MP4** 导出，完成后给出保存的链接。`index.html` 的全部内容就是这些：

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

要下载的只有这个包，3.0 MB。下载完以后，用脚本照上面的命令跑、选一个视频，大约一秒就看到第一帧（Linux 上的 Chrome，Mac 上的 Chrome 和 Safari 都试过）。访问网页的人要加载 2.7 MB（服务器开了压缩）或 8.5 MB（没开）。

- **这个包**在本仓库的 [release](https://github.com/AFK-surf/pion-native/releases/tag/ffmpeg_web-v0.3.18) 里，不在 npm 的仓库里。那里的 `.zip` 内容相同，给不用 npm 的网页：`src/` 和 `dist/` 必须相邻，而且和网页同源（协议、域名和端口都相同）。
- **在哪里能用**：引擎用到的功能，浏览器只在 `https:` 和 `localhost` 上开放，双击打开的本地文件不行。不需要特殊的响应头（不用 `COOP`、`COEP`）；如果网页设了内容安全策略（CSP），`script-src` 里要有 `'wasm-unsafe-eval'`。
- **还没有 TypeScript 的类型声明。**

### 配合 Vite

把 `index.html` 里那一行改成 `import { Engine } from 'ffmpeg-web';` 就行，不需要任何配置。

```sh
npm install --save-dev vite
npx vite         # http://localhost:5173，代替 serve.mjs
npx vite build   # 生成到 dist/，放到任何网页服务器上都行
```

以上用 Vite 8.4 试过。**Vite 7 和更早的版本**在 `npx vite` 下会报 “The worker did not start.”（`build` 出来的没有这个问题），要加一个 `vite.config.mjs`，让它不要改动这个包：

```js
import { defineConfig } from 'vite';

export default defineConfig({
  optimizeDeps: { exclude: ['ffmpeg-web'] },
});
```

其他打包工具（包括 webpack）没有试过。

## 用法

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

| 调用 | 得到什么 |
| --- | --- |
| `engine.load()` | `{ version, license }`；在打开第一个文件之前先把 FFmpeg 加载好 |
| `engine.open(blob, { signal })` | 一个 media（打开的文件）：`durationUs`、`format`、`bitRate`（整个文件的）、`video`（`width`、`height`、`fps`、`codec`、`bitRate`（文件没写就是 0）、`decodable`）或 null、`audio`（`codec`、`sampleRate`、`channels`、`decodable`）或 null |
| `src/engine.js` 导出的 `CLOCK` | 保存草稿时，和剪口一起记下这个数。没记过按 1 算。只有引擎改变画面或声音的时间时才会递增。`CLOCK = 2` 时，如果 MP4 里有至少两段能显示画面，视频逐段按剪辑表计时，声音时间不变。 |
| `media.times` | 用 `Blob` 存放原片按当前时钟计的画面显示时刻，尚未应用你的剪辑。每个时刻都是以微秒为单位的 `Float64` 数值。用 `new Float64Array(await media.times.arrayBuffer())` 读取。时刻由早到晚，可以重复，不含段号。索引不足以给出这些时刻时为 `null`，此时仍可能有 `videoEdits`。文件截断时可能只有断处之前的画面时刻。 |
| `media.videoEdits` | MP4 视频轨有至少两段能显示画面时，按播放顺序给每个有画面的段一个 `{ startUs, previousFirstUs, firstUs, previousUntilUs }`，重复的段也逐次列出。其他情况给 `[]`，沿用旧时间。单位是微秒。当前时刻和 `media.times` 共用零点，两个旧时刻沿用旧稿的零点。如果旧版打开文件时没读到第一张画面之前的声音，这两个零点可能不同。`startUs` 是留白之后该段的开始时刻，第一张可见画面可能更晚，在 `firstUs` 出现。`previousFirstUs` 是 0.3.11 及以前给这张画面的时刻。有负的合成偏移时，这个时刻可能为负。`previousUntilUs` 是按旧时间算，该段最后一张可见画面何时被替换（不含这一刻）。按影片中的段落顺序往后找。遇到有画面严格晚于它的第一段，取该段中满足条件的最早显示时刻。先按轨道原始刻度比较，再取整到微秒。`null` 表示遮挡要保留到片尾。打开按 1 保存的草稿时，可对照 `previousFirstUs` 和 `firstUs` 找到接缝移动处的剪口。按 2 存过以后，重开时不要再挪。 |
| `media.frame(atUs, { edit, maxWidth, maxHeight, quick })` | 剪辑后的视频在那个时间的画面，是一个 `ImageBitmap`；如果后来又调用了一次，前一次就作废，得到 null。画中画只改位置、圆角、不透明度时不用再解码。拖动改大小的过程中传 `quick: true`：这时只把已有的画面拉伸，所以松手后要不带它再要一次 |
| `media.play(edit, { fromUs, maxWidth, maxHeight, sounds, onPicture, onState, takesOver, shiftUs, sameUntilUs })` | 一个 `Playback`，见下文；它会结束上一个（传入正在播放的 `takesOver`，可以交叉淡化） |
| `media.thumbnails(times, onPicture, { edit, maxWidth, maxHeight, signal })` | 对每个时间调用一次 `onPicture({ index, atUs, bitmap })`；如果要由 FFmpeg 解码，给的是那个时间之前的关键帧 |
| `media.peaks(count, { onProgress, signal })` | 一个 `Float32Array`：把文件分成若干段，每段按 48 kHz 全声道取最响的值，0 到 1；没有声音就报 `no-sound` |
| `media.denoise({ onProgress, signal })` | 用独立的 `xiph/rnnoise` v0.1.1 Wasm（`dist/rnnoise.wasm`，BSD-3-Clause，首次用到时才按需下载）给人声降噪：按 30 秒分块边解边降（最多 2 个 Web Worker 并行，开头倒放 2 秒热身、段间 2 秒预热拼接、左右声道相同时只算一份），直接写入 OPFS 私有存储（不支持时回落内存 `Blob`），返回缓存的 48 kHz PCM16 WAV `File`/`Blob`（无可用音轨时返回 `null`）。浏览器若清掉缓存的 WAV，下次用到时会从原片重新降噪。返回的 `File` 在 `media.close()` 之后便无法再读取 |
| `media.loudness({ denoise, signal })` | 文件按成片声道混音后的积分响度（ITU-R BS.1770-4，单位 LUFS；单声道按双声道同放、多声道按浮点缩成立体声），没有声音、不足 0.4 秒或全片静音时返回 `null`；跑过 `peaks()` 时直接复用同一遍结果；传入 `denoise: true` 时测量降噪后的响度并独立缓存 |
| `media.samples({ startUs, endUs, signal })` | 一个 `Float32Array`：文件里这一段的声音，最多十分钟，格式是语音识别要的：单声道、每秒 16000 个采样，没有声音的地方是静音；整个文件没有声音就报 `no-sound`，文件在这一段里断掉就报 `incomplete` |
| `media.lengthUs(edit)` | 剪辑后的视频有多长 |
| `media.plan(edit, { shortSide, videoBitRate, sounds, overlays, copy })` | `width`、`height`、`lengthUs`、`bytes`（估计值）、`decodedBy` 和 `encodedBy`（`browser` 或 `ffmpeg`）、`roomBytes`、`copy`（`{ possible: true, sound, bytes, reserveBytes, encodedUs, encodedBytes, patch? }`，其中 `sound` 是 `'copy'`、`'encode'` 或 `'none'`——对缺少完整包索引的长容器，`plan` 只检查剪口首尾而不通读整段中间，因此深处内损或无法桥接的空洞仍可能让 `export` 重编声音并返回 `'encode'`，`bytes` 估计成片大小，其中重编画面预计占 `encodedBytes` 字节。`reserveBytes` 是为编码器超出目标码率时预留的总空间，画面全都照搬时等于 `bytes`。两者都不能保证上限，预留不足时仍可尝试导出。`encodedUs` 是非关键帧剪口或改动段落附近需要重编的成片时间线微秒数，画面全部原样复制时为 0，`patch` 为 `true` 表示仅重编改动段落、未改 GOP 原样复制；或 `{ possible: false, because, sound, at? }`） |
| `media.export(edit, { shortSide, videoBitRate, sounds, overlays, copy, handle, onProgress, signal })` | `file`、`bytes`、`lengthUs`、`width`、`height`、`ms`、`copied`、`patch`（为 `true` 表示仅重编改动段落、未改 GOP 原样复制）、`because`（未走直拷的原因，直拷成功时为 `null`）、`sound`（`'copy'`、`'encode'` 或 `'none'`，反映实际走的声音路径）、`soundBy`（`'browser'`、`'ffmpeg'`，拷贝或无声时为 `null`）、`encodedUs`、`decodedBy`、`encodedBy`、`storedIn`、`fellBack`（复制或浏览器的编解码器在哪一步失败、因此换了别的办法；没有就是 null）、`release()`；同一时间只能导出一个。`copy` 默认是 `'auto'`：原样复制没有改动的画面，非关键帧 H.264/HEVC 剪切点仅重编边界 GOP 桥接，在兼容的 8 位有限范围 H.264/HEVC 视频中改动占比不超过 60% 时对叠图（`overlays`）、画中画（`over`）、转场（`enter`）、放大局部（`zooms`）、淡入淡出和单段滤镜仅重编改动段落、其余 GOP 原样复制，声音未改动时对 AAC-LC 只重编剪切处，加了配乐（`sounds`）、调了音量或拼接含无声片段时仍原样复制画面、只重编声音（缺少索引结尾的截断输入会闭环报错，损坏的 NAL 长度会回退到重编，而 NAL 长度完好的包内负载损坏仅在重编时检出）；`'never'` 则一律重新编码，用在 `plan` 里还可以免去为此读文件。凡是需要重新编码声音的导出（包括只转了画面、调低音量等情况），只要浏览器支持，均优先使用 WebCodecs `AudioEncoder` 编码为 48 kHz 双声道 AAC-LC（单声道或 44.1 kHz 源片会转为 48 kHz 双声道），不支持或失败时自动回退 FFmpeg AAC；未改动声音的原样复制保持逐字节不变 |
| `media.plan(edit, { format: 'gif', longSide, fps, … })`、`media.export(edit, { format: 'gif', longSide, fps, overlays, handle, onProgress, signal })` | 换成 GIF 动图，见下文 |
| `engine.join({ 1: media, 2: another })` | 把几个文件当成一个用，media 的调用除了 `peaks`、`denoise`、`loudness` 和 `samples` 都有；见下文 |
| `media.close()`、`engine.close()` | 之后再用就会抛出 `closed` |

**播放**：每张画面到该显示的时候，会交给 `onPicture(picture, atUs, { width, height })`。画面是 `ImageBitmap` 或 `VideoFrame`，用完**必须调用它的 `close()`**，否则存放画面的内存很快就会用光。两种都能画到 canvas 上。在 Firefox 里总是 `ImageBitmap`，因为它的 WebGPU 不接受 `VideoFrame`。声音由引擎播放，画面跟着声音的时钟走。来不及做出画面时，声音继续，跳过一些画面，但大约每半秒仍会有一张；结尾的最后一张会等，最多等两秒。这时画面可能会晚：一台处理起来要花视频时长九倍时间的设备，会晚 0.2 到 0.3 秒左右。如果 FFmpeg 解码跟不上播放速度，引擎会跳到附近的关键帧。临近剪口时，引擎还会提前开始解下一段，减少声音已经切换、画面还停在上一段的时间。

声音和画面一起停下来等，只有这几种情况：

- 没有声音；
- 视频里一张画面都没有出来；
- 为了保证**画面最多晚一秒左右**：浏览器解码比播放慢，而且两秒内没有可以接着解码的关键帧。关键帧很少、只有一个，或者是开放式 GOP（关键帧后面的画面还要参考它前面的内容）时，会这样。这时声音和画面都会停下，等解码追上来，状态是 `waiting`。

`Playback` 有 `pause()`、`resume()`、`stop()`、`positionUs`、`state`（`waiting`、`playing`、`paused`、`ended`、`stopped`；每次变化都会通知 `onState`）和 `done`（一个 promise，结果是 `ended` 或 `stopped`）。请在点击事件里调用 `play`：在用户点击之前，浏览器不让网页出声，状态会一直是 `waiting`。

**播放中改了剪辑**，可以传 `takesOver: playback`。新剪辑准备好之前，旧剪辑会接着放已经缓冲的部分。两边还有相同内容，就可以交叉淡化，接着放下去。时间都按剪辑后的视频算，单位是微秒。

- `shiftUs` 是正在放的内容在新剪辑里的时间减去原来的时间，默认是零。在播放位置之前剪掉一秒，后面的内容就提前一秒，传 `-1_000_000`。撤销这次剪辑，传 `1_000_000`。
- `sameUntilUs` 是从正在放的地方往后，两边第一次出现差异的时间，按**新剪辑**算。默认到片尾都一样。旧剪辑放到这里为止。如果播放位置已经到了剪口，新的就从剪口接着放。

比如，`shorter` 从剪辑后的视频里剪掉了 `[aUs, bUs)` 这一段。

```js
const how = playback.positionUs >= bUs ? { shiftUs: aUs - bUs } : { sameUntilUs: aUs };
playback = media.play(shorter, { takesOver: playback, ...how, onPicture });
```

剪掉了正在放的内容，或者旧剪辑放完了缓冲、到了剪口而新的还没准备好，播放可能短暂停一下。已经交给设备的声音可能还会响一小会儿。新剪辑还在 `waiting` 时，拖动滑块只记下最新的值，等状态变成 `playing` 再调一次 `play`。设备有延迟时，旧剪辑最后几张画面可能在新剪辑开始后才送到。每个 `onPicture` 收到的都是各自剪辑里的时间，新剪辑的 `positionUs` 从一开始就算进了 `shiftUs`。

`sounds` 跟着剪辑的时间走，时间一挪，配乐可能会跳。旧剪辑正在播放时，新的从那里接手。旧剪辑停着时，可以传 `fromUs` 指定新位置。改了正在放的内容的快慢时，只用 `fromUs` 重新播放。

时间的单位都是微秒。给了剪辑（`edit`），就是剪辑后视频的时间，否则是文件里的时间。

**如果文件的画面比声音开始得晚**，在画面开始之前一直显示第一张：取画面、缩略图、播放和导出都是这样。声音的位置不动。（只有播放时，如果画面晚 30 秒以上才开始，才不等它，先只放声音。）

**剪辑（edit）只是普通数据**，所以能存成 JSON、发送、撤销。没写的部分保持原样：

| 字段 | 取值 |
| --- | --- |
| `parts` | `[{ startUs, endUs, speed, keepPitch }]`，按播放顺序排列，`speed` 从 1/16 到 16；`keepPitch: false` 时音调随速度变化。同一段可以出现多次。剪口落在一张画面中间时，占得少的那边如果不到半格，就不显示这张画面。这样，手机拍早或拍晚几毫秒的画面，剪掉以后再换帧率或放慢，也不会闪出来。剪在画面正中间附近时，和 0.3.3 可能差一张。两段在同一个文件里接着播时，每张画面照原来的时间显示 |
| `rotate`、`flip` | 顺时针转几个 90 度；然后 `true` 表示左右翻转 |
| `aspect` | 结果的宽 / 高，0.1 到 10；`null` 就是旋转后画面的比例。结果的尺寸只由它和 `rotate` 决定 |
| `zoom`、`center` | 1 到 8；`{ x, y }`，是旋转翻转后画面里的位置，0 到 1，为了不超出边缘会自动移动 |
| `tilt` | 顺时针 -45 到 45 度；会放大到四个角都没有空白 |
| `look` | `none`、`film`、`warm`、`cool`、`fade`、`mono`；下面两行会叠加在它上面 |
| `brightness`、`warmth` | -1 到 1 |
| `contrast`、`saturation` | 0 到 2，1 表示不变 |
| `volume` | 0 到 12 |
| `denoise` | `true` 或 `false`（默认 `false`）；开启后先用 RNNoise v0.1.1（按需加载 `dist/rnnoise.wasm`）对视频原声降噪，再做音量、淡入淡出和混音；画面未改动时仍原样直拷 |
| `fadeInUs`、`fadeOutUs` | 整个视频开头和结尾的淡入淡出，画面和声音都有 |

**每一段可以有自己的设置**：段里写了 `look`、`brightness`、`contrast`、`saturation`、`warmth`、`volume`、`zoom`、`center` 和 `tilt`，就代替整个剪辑的同名设置。段里的 `fadeInUs` 和 `fadeOutUs` 是这一段自己的淡入淡出，按剪辑后视频的时间算，和整个视频的淡入淡出叠加。`aspect`、`rotate` 和 `flip` 只能用于整个视频，写在段里会报 `bad-edit`。设置从这一段的第一帧开始生效。在设置改变的地方，或者一段在文件里不是紧接着上一段的结尾，两边各有 5 毫秒的音量渐变，免得声音「咔」的一响；这不占用时间。其他的段直接接上。

**在视频下面垫声音**，比如音乐：`sounds` 是 `[{ media, startUs, endUs, atUs, volume, fadeInUs, fadeOutUs, duck, speech, denoise }]`，最多 100 个，`play`、`plan` 和 `export` 的写法一样。`media` 是一个打开的、有声音的文件；`startUs` 到 `endUs` 是取其中哪一段（不写就是全部）；`atUs` 是它在剪辑后的视频里什么时候开始；`duck`（默认 `false`）为 `true` 时，人声高过 -34 dBFS 就把这条垫乐压低 12 dB、低过 -37 dBFS 才放开（35 毫秒压下、350 毫秒保持、400 毫秒回升；从哪里开始播都和导出一样）；`speech`（默认 `false`）为 `true` 时，这条声音（例如画中画或录制旁白）和视频自己的声音一起作为人声参与压低判断（同一条不能同时写 `duck` 和 `speech`）；`denoise`（默认 `false`）为 `true` 时会在混音前先用 RNNoise 对这条声音做人声降噪（若 `media` 尚未缓存会先降噪）。除了 `media` 都可以不写。它们可以重叠，和视频自己的声音相加；视频的 `volume` 不影响它们，整个视频的淡入淡出会影响。超出视频结尾的部分会剪掉，`fadeOutUs` 也就在那里结束。没有声音的视频这样就有了声音。这时导出的声音是双声道、48 kHz。其中某一个出错时，错误的 `sound` 里有它的编号；它的文件缺了后面，而要用的那一段超出了还在的部分，导出也会这样报 `incomplete`（见下文；播放时从那里起它没有声音）。它们不属于剪辑（edit），因为文件不是普通数据。

**太响的地方**会压到 -3 dB：在它到来前 5 毫秒压下来，过后再慢慢恢复，而不是直接削掉。只在有 `sounds`，或者有大于 1 的 `volume` 时才这样做。这时导出的声音是双声道、48 kHz，未改动的画面仍原样复制（`plan` 返回 `copy.possible: true, sound: 'encode'`）。两样都没有，声音就保持原来的响度。

**在视频上叠图片**，比如标题：`overlays` 是 `[{ image, x, y, width, height, fromUs, untilUs }]`，最多 10,000 个，用于 `plan` 和 `export`。`image` 是一个 `ImageBitmap`，仍然归网页所有；也可以是图片文件（PNG）的 `Blob`，像字幕那样有几百个时，占的内存少得多；位置按画面的比例写（0 到 1，可以伸出边缘，超出的部分剪掉）；时间是剪辑后视频的时间，不包含 `untilUs` 那一刻。都不写，就是从头到尾盖住整个画面。后面的叠在前面的上面。图片的像素数和它盖住的区域正好一样时，会原样放上去，所以网页应该按 `plan` 给的 `width` 和 `height` 来画标题，边缘对齐整数像素；不一样的会放大或缩小。**网页要自己显示同样的图片**，放在 `frame` 和 `play` 的画面上方：这样拖动图片时，不用每一步都重新取画面。视频的淡入淡出不影响它们。完全看不到的图片（在画面外，或者在视频结束后才开始）会略过。`enter`、`leave`、`move` 说它怎么进来、离开和移动，见下面的**动效**。

`ffmpeg-web/edit.js` 里的 `turned(edit, quarters)` 和 `flipped(edit)` 返回一个新的剪辑，画面按用户看到的样子旋转或翻转，各段的设置也一起处理，可以直接给旋转、翻转按钮用。

**一个剪辑用几个文件**：`engine.join` 按网页自己选的编号接收 media；在它返回的对象上调用 `add(number, media)` 可以再加一个。每个文件都必须有画面（否则报 `no-picture`）。关闭它不会关闭那些 media；关闭某个 media，会结束正在用它的东西。下面这些字段是给它用的；`canvas` 和 `fit` 对单个文件也能用：

| 字段 | 取值 |
| --- | --- |
| `canvas` | `{ width, height, fps }`，结果的尺寸和帧率，代替文件自己的；`rotate`、`aspect` 和 `shortSide` 在此基础上生效。不写就用第一段所在文件的 |
| 段里的 `file` | 这一段来自几号文件。不写 `parts` 就是按编号顺序放完所有文件 |
| 段里的 `fit` | 比例不同的画面怎么放进去：`fill`（不写时也是它）剪掉超出的部分；`whole` 显示全部，两边加黑边，对 `zoom`、`center` 和 `tilt` 来说黑边也是画面的一部分；`blur` 和 `whole` 一样，只是黑边的位置换成同一个画面，放大、虚化、稍微压暗 |

帧率比 canvas 高的会丢掉一些画面，低的会重复一些，都按时间来算。颜色全部变成 BT.709，转换时以每个文件自己写明的颜色为准；如果由 FFmpeg 编码，而且高度不到 720 行，用的是 BT.601，文件里也会这样标明。声音是双声道、48 kHz；没有声音的段，在它的画面期间是静音；如果所有文件都没有声音，结果也没有。和某一个文件有关的 `EngineError`，它的 `file` 里有那个文件的编号。一个文件关闭之后，正在用它做的东西都会结束，导出除外；用到它的剪辑会以 `closed` 失败；其他的照常，`lengthUs` 仍然能回答，`add` 也可以把它的编号给别的文件。`close` 会结束用这几个文件一起做的东西，但不包括导出；文件本身仍然开着。

**转场**：片段里的 `enter` 说它怎么接替前一段，写成 `{ kind, lengthUs, from }`；null 是直接切换，不写也一样。第一段不能有。

| 字段 | 取值 |
| --- | --- |
| `kind` | `dissolve`：叠化，一个画面渐渐变成另一个；`black`、`white`：经过黑色或白色；`push`：后一段把前一段推出去；`wipe`：擦除，后一段逐渐露出来，两边都不动 |
| `lengthUs` | 0.1 到 3 秒 |
| `from` | `push` 和 `wipe` 从哪边来：`right`（不写就是它）、`left`、`top`、`bottom`；写在其他几种里不起作用 |

- **视频的总长不变，声音也不变**，声音仍是直接切换。转场以切口为中心，两边各占一半。它在前后两段里各自最多占一半，不够长就自动缩短：`ffmpeg-web/edit.js` 里的 `entersOf(edit, { fpsNum, fpsDen })` 会说出每个转场实际占哪些帧，要在界面上画出来时就用它。
- **剪掉的画面不会在转场里露出来。** 切口之前，后一段停在它的第一张画面上等着；过了切口，前一段停在它的最后一张上。占画面大头的，始终是正在播放的那一段，和声音对得上。
- 这个切口上两段自己的淡出和淡入（`fadeOutUs`、`fadeInUs`）不起作用，整个视频的淡入淡出照常，转场中间的白色也跟着变暗。
- `frame`、`play` 和 `export` 都有转场，`thumbnails` 没有。设备太慢、来不及同时做两个画面时，播放里第二个画面会晚一点出来，声音不停；导出则每一张都等。有转场的导出在兼容的 8 位有限范围 H.264/HEVC 视频中改动占比不超过 60% 时，只重编转场段落、未改 GOP 原样复制（`plan.copy` 为 `possible: true, patch: true`）；否则不会原样复制（`plan` 会说 `transition`）。

**画中画**：剪辑里的 `over` 是一个列表，里面的片段盖在视频上，一个接一个：

| 字段 | 取值 |
| --- | --- |
| `file`、`startUs`、`endUs`、`speed` | 和 `parts` 里的一样。只有一个文件时 `file` 可以不写 |
| `atUs` | 从什么时候开始，按剪辑后视频的时间算 |
| `box` | `{ x, y, width, height }`，放在哪里，按成片宽高的比例写，不能超出画面。片段会以中间为准裁成这个形状 |
| `radius` | 圆角，按框短边的比例写：0（不写就是它）到 0.5 |
| `opacity` | 0 到 1（不写就是 1） |
| `enter`、`leave`、`move` | 怎么进来、离开、移到另一处，见下面的**动效** |
| `look`、`zoom`、`center`、`tilt` 等段里能写的设置 | 只管这个片段。没写的就是不变，不跟随整个剪辑 |

- **视频的总长不变，声音也不变**：超出结尾的部分会被剪掉，盖上去的片段没有声音。两个片段时间重叠会报 `bad-edit`。
- 它盖在转场上面，导出时加的图片（`overlays`）又盖在它上面。整个视频淡入淡出时它也跟着变暗；整个视频的 `rotate` 和 `flip` 不会转动它。
- `frame`、`play` 和 `export` 都有它，`thumbnails` 没有。设备太慢、来不及同时做两个画面时，播放会用稍早的一张，或者先不显示，声音不停；导出则每一张都等。有画中画的导出在兼容的 8 位有限范围 H.264/HEVC 视频中改动占比不超过 60% 时，只重编画中画段落、未改 GOP 原样复制（`plan.copy` 为 `possible: true, patch: true`）；否则不会原样复制（`plan` 会说 `over`）。
- 它实际盖住成片的哪些像素，用 `ffmpeg-web/edit.js` 里的 `overBox(box, { width, height })` 算。

**动效**：加的图片（`overlays`）和画中画都可以写怎么进来、怎么离开、怎么移到另一处。两边写法一样，都是下面三个字段；写 null 或者不写就是没有：

| 字段 | 取值 |
| --- | --- |
| `enter` | 怎么进来，`{ kind, durUs }`。`fade`：慢慢显出来；`slide`：一边显出来，一边从稍低一点的地方升到位；`pop`：从 0.6 倍大弹出来，中间会冲到大 3.4%，再落回原大。`durUs` 是用多久，不写就是 350,000 |
| `leave` | 怎么离开：和进来相反，只有 `pop` 不会先变大，就是越来越小。不写 `durUs` 就是 `enter` 所用时间的 0.7 倍（没写怎么进来，就按 350,000 算） |
| `move` | `{ x, y, width, height, easeUs, go, back }`，另一处位置：进来以后移过去，停在那里，离开之前再移回来。去和回各用 `easeUs`，不写就是 600,000。`go: false` 是一开始就在那一处，`back: false` 是最后停在那一处 |

- **这些时间都算在它出现的那一段里面**，那一段太短就各自缩短：`ffmpeg-web` 里的 `motionDurs(item)` 会说出最后各用多久，`{ dur, enterUs, leaveUs, easeUs }`。
- **看起来是匀的**：路上的位置和大小都不按整像素跳；停着的时候落在整像素上，就是没有动效时盖住的那些像素。
- **会动的图片只给一张**，按停着时的大小画：`ffmpeg-web` 里的 `wholeBox(box, { width, height })` 会说出一个框盖住哪些像素，`{ left, top, width, height }`。有 `move` 的，宽取两处里较宽的，高取两处里较高的。伸出画面边缘的部分也要画上，因为它可能会移进来。路上的其他大小都从这一张算出来。只有淡入淡出的，和以前一样给。
- **停着的时候可以切成两半**，比如视频在那里切了一刀，每一张画面都不会变：前一半写 `leave: null` 和 `back: false`，后一半写 `enter: null` 和 `go: false`，时间都用切之前 `motionDurs` 给的。画中画的某一半要是什么动效都不剩了，给它写 `enter: { kind: 'pop', durUs: 0 }`，画面就和另一半对得严丝合缝。
- 某个时间它在哪里，用 `ffmpeg-web` 里的 `motionAt(item, atUs, { width, height })` 算，得到它在这么大的画面上的 `{ visible, opacity, x, y, width, height, scale, reveal }`，单位是像素：和出画面用的是同一份数，网页在播放时自己显示这些图片就用它。`item` 就是 `overlays` 里的一项，`fromUs` 和 `untilUs` 都要写上；画中画写成 `{ ...box, fromUs, untilUs, enter, leave, move }`，它停着时以 `overBox` 为准，两边最多差一个像素。网页自己逐字显示的文字，在这里写 `enter: { kind: 'type', durUs }`，`reveal` 会说出现了多少，0 到 1；导出时写这一种会报 `bad-edit`。

**放大局部**：剪辑里的 `zooms` 是一个列表，说哪几段时间里把画面的哪一块放大来看，比如录屏里点的那个按钮：

| 字段 | 取值 |
| --- | --- |
| `fromUs`、`untilUs` | 从什么时候到什么时候，按剪辑后视频的时间算；推过去和退回来都算在里面 |
| `x`、`y`、`width` | 把成片的哪一块放到和整个画面一样大：离左边、上边多远，有多宽，都按成片宽高的比例写。`width` 是 0.25（放大 4 倍）到 1。高也是这个比例，所以这一块总和成片一个形状 |
| `easeUs` | 推过去要多久，退回来也是这么久：不写就是 600,000，最多占这一段的三分之一。写 0 就是直接切过去 |

- **看起来是匀的**：起步和收尾都慢，一张到一张按倍数放大，不是每张多出同样的像素。前一段结束时后一段正好开始（相差不到 1 毫秒）的，画面从前一块直接移到后一块，中间不退回全景。两段时间重叠会报 `bad-edit`；伸出边缘的往里挪，太小的放宽。
- **它是最后一步**：这时画面已经裁好、转好、摆正，黑边或虚化的背景也在里面，转场中间也一样。画中画和导出时加的图片（`overlays`）不算在内，位置和大小都不变。
- **像素直接取自原片**，不是把缩小了的成片再放大：3840x2160 的片子导出成 1920x1080，放大两倍来看，和不放大时一样清楚。
- `frame`、`play`、`thumbnails` 和 `export` 都有它，GIF 里也有。有放大局部的导出在兼容的 8 位有限范围 H.264/HEVC 视频中改动占比不超过 60% 时，只重编放大的段落、未改 GOP 原样复制（`plan.copy` 为 `possible: true, patch: true`）；否则不会原样复制（`plan` 会说 `changed`）。`turned` 和 `flipped` 会带着这些块一起转、一起翻。
- 某个时间看到的是哪一块，用 `ffmpeg-web` 里的 `viewAt(zooms, atUs)` 算，得到 `{ x, y, width }`：和出画面用的是同一份数，网页要在旁边画点什么就用它。

**打码**：剪辑里的 `covers` 是一个列表，说一个文件里有哪些东西不能让人认出来，比如一张脸、一个电话号码：

| 字段 | 取值 |
| --- | --- |
| `file` | 打在哪个文件上，和 `parts` 里的写法一样。只有一个文件时可以不写 |
| `startUs`、`endUs` | 从什么时候到什么时候，按这个文件自己的时间算，不含 `endUs` |
| `x`、`y`、`width`、`height` | 盖住哪一块，按这个文件摆正后的画面的比例写：就是单独放它时看到的画面，剪辑还没有裁它、转它、移它 |
| `shape` | `box`（不写时也是它），或者 `round`：框里放得下的那个椭圆 |
| `look` | `blocks`（不写时也是它）是马赛克，每一格是那里的平均色；`blur` 是模糊；`plain` 是整块涂成 `colour` |
| `strength` | 1、2（不写时也是它）或 3：格子有多大，或者模糊得多厉害 |
| `colour` | `plain` 用什么颜色，不写就是 `#000000` |

- **码跟着文件走，不跟着剪辑后的视频走。** 不管怎么剪、怎么换先后、怎么变速，文件里的那一刻只要看得见就盖着：转场里、画中画里、代替黑边的虚化背景里、单张画面里都一样。
- **先盖住，再做别的**，放大局部也排在它后面：推近了看，码和它盖住的东西一起变大，边上也不会露出来。
- **宁可多盖，不少盖。** 一张画面停在屏幕上的时间里，只要有一点落在码的时间内，它从头到尾都盖着。第一张画面从片子开头就算在屏幕上，声音比它先开始也一样。只要沾到一点的像素都算在内；画面的颜色是两个像素一存，所以方的每边最多还会多盖三个像素，圆的在一个像素之内收边。底下的东西一点都不会透出来，贴着画面边缘也一样：模糊到了边上，就拿最靠边的那一行、那一列接着往外算。
- 强弱既看画面多大，也看码多大，哪个算出来更狠就用哪个：小字认不出来，占满画面的脸也认不出来。几个码叠在一起时，列表里靠后的在上面。
- `frame`、`play`、`thumbnails` 和 `export` 都有它，GIF 里也有。盖着的画面，它的数据包一个也不会原样复制过去：在兼容的 8 位有限范围 H.264/HEVC 视频中改动占比不超过 60% 时，只重编打码的段落、未改 GOP 原样复制（`plan.copy` 为 `possible: true, patch: true`）；否则不会原样复制（`plan` 会说 `changed`）。各段里都看不到码的剪辑，和没写 `covers` 时完全一样。
- 网页要在旁边画点什么，用 `ffmpeg-web` 里的这几个函数，和出画面用的是同一份数：`coverRect(cover, width, height)` 说它盖住摆正后这么大的画面里的哪些像素（`{ x0, y0, x1, y1, width, height }`），`coverContains(cover, width, height, x, y)` 说某个像素盖没盖住，`coverStrength(cover, width, height)` 说格子至少多大、模糊有多远（`{ block, sigma }`），`coverGrid(cover, width, height)` 说格子的边在哪儿（`xs`、`ys`）。

**错误**都是带 `reason` 的 `EngineError`：`cancelled`、`closed`（文件或引擎已经关闭）、`busy`（上一个导出还没完成）、`not-a-video`、`no-decoder`、`no-picture`（文件里没有画面，或者没有一张完整的）、`no-sound`（声音同理）、`bad-edit`、`no-space`、`file-gone`、`incomplete`（见下文）、`out-of-memory`、`failed`。剪辑里如果有表格中没有的字段、数值或类型，就是 `bad-edit`；引擎不会去猜。

加载 `ffmpeg-core.wasm` 时，服务器若返回 HTTP 错误，引擎会报 `failed`，在消息里给出状态码，由页面决定何时重试。如果下载途中断线，引擎会自动重试一次。再次断线也报 `failed`。

**GIF 动图**里的画面和导出成 MP4 时一样，转场、画中画、动效、放大局部和打码也在，只是没有声音（给了 `sounds` 也不报错，直接不用），放完自动从头再放，一直循环。`longSide` 是长边的像素数，16 到 1080，不写就是 480，不会比剪辑后的视频更大；`fps` 是每秒几张，1 到 50，不写就是 12。`shortSide`、`videoBitRate` 和 `copy` 只用于 MP4，写在这里会报 `bad-edit`；反过来，MP4 也不接受 `longSide` 和 `fps`。这个引擎能做哪些格式，看 `ffmpeg-web` 里的 `FORMATS`。`encodedBy` 总是 `ffmpeg`，`copied` 总是 false。GIF 有多大，要看画面里动的东西有多少，事先算不准，所以 `plan` 给的 `bytes` 是 null；导出时 `onProgress({ progress, bytes })` 会告诉你已经写了多少。前面将近一半的时间里它是 0：所有画面共用 256 种颜色，FFmpeg 要先看完整个视频选好颜色，才开始写第一张。GIF 的时间以百分之一秒为单位，所以每秒 12 张时，每张停 8 或 9 个单位；误差不会越积越多，总长度最多差百分之一秒。视频短得不够一张画面时，也会有一张。不管视频多长，内存里同时只有一张画面，另外记着每种颜色出现过多少次：前 65,536 种颜色逐一记，之后再出现的，和已有颜色只差最后一位的就算作同一种，所以这份记录再大也就约 120 MB，那得是满屏噪点的视频。文件写到哪里，和 MP4 一样。

降低帧率可能跳过一闪而过的画面，剪口也一样。比如把每秒 30 张的原片做成每秒 12 张的 GIF，原片前两张的开始时间离第 0 格都最近，这一格取后面那张。按原帧率调用 `media.frame(0)` 取静止图，看到的是第一张。

引擎先缩放画面，用 4:2:0 采样颜色，再选调色板。这样做可能让颜色交界处变柔和，也会影响文件大小，在大片纯色的图形上尤其明显。GIF 测试把**同一组缩放后的 4:2:0 画面**交给引擎和 `ffmpeg` 命令，比较文件大小和 RGB 峰值信噪比（PSNR）。测试允许的大小差 5% 和画质损失 0.3 dB 只适用于这一步。两边各自从原片开始转换时，差距可能更大。

**后面缺了一截的文件**，比如没下载完的：文件完整时 `media.missing` 是 null，否则是 `{ fromUs, lengthUs }`。

- **带索引的 MP4 和 MOV**，一打开就知道从什么时候起缺了：`fromUs`，画面和声音里先断的那个为准。`durationUs` 也就变成它，其他一切照常，用的是还在的部分；`lengthUs` 是原来有多长。
- **分段的 MP4** 也一样，只是 `lengthUs` 是 null，因为它们不说原来有多长。原样复制这种文件时，结尾可能多出最多大约一秒，有画面，没有声音。
- **MKV 和 WebM** 只说得出缺了东西，`fromUs` 是 null（没写自己有多长的，还剩多少就算多长，`fromUs` 就是那个时间）。导出如果用到了缺的部分，会以 `incomplete` 失败，不留下文件，错误的 `atUs` 是文件里的那个时间。在它之前什么都不缺：到 `atUs` 为止的导出能成功。只要是文件读不下去的错误，都带有这个时间。
- **打不开的**：索引放在文件最后的 MP4 和 MOV，后面一断，索引就没了或者不完整；还没到第一张画面或第一段声音就断了的文件。报的也是 `incomplete`。
- **认不出来的**：传输流（TS）不说自己原来有多长，会当成一个短一些的文件。

文件中间损坏不属于这种情况。

**导出的文件有多大**：`videoBitRate` 是画面编码器的平均目标，单位是比特每秒，1000 到 1e9；画面很短或者变化很多时，实际会超过它。这个数是按 H.264 定的；如果只能由 FFmpeg 编码成 MPEG-4 Part 2，会用它的两倍。不写的话，是每像素 0.1 比特，至少 400 kbit/s，和原文件的码率无关。声音另加 160 kbit/s。如果要的码率超过浏览器的 H.264 编码器能接受的（Chrome 接受了 100 Mbit/s，没有接受 300），导出就变成 MPEG-4 Part 2。`plan` 的 `encodedBy` 会事先说明，除非浏览器要到编码时才发现（Chrome 在 370 Mbit/s 时就是这样）：以导出结果里的为准。

**导出到哪里**：给了 `handle`（来自 `showSaveFilePicker`）就写到那里；否则写到浏览器给这个网站的私有磁盘空间（支持时用单独的 `pion-ffmpeg` 存储桶，其他情况用默认桶）；再不行就放在内存里，最多 1 GiB。前两种情况下，`file` 在磁盘上。交出私有空间里的成片前，引擎核对文件大小，并读取首尾各一个字节。文件已丢失或无法读取时，导出报 `reason: 'file-gone'`、`outside: 'storage'`。**引擎会把上一份成片保留到下一次导出成功、调用 `release()` 或者网页关闭为止**。导出失败或取消时，引擎会留下上一份。浏览器随时可能清理网站数据，请及时另存。网站数据被清理后，请丢弃原有的私有文件，别再读取。部分旧版 Chromium 读取这些文件时可能连新文件也一起清掉。网页用完后调用 `release()` 释放磁盘空间。导出到 `handle` 失败或取消之后，用户刚起名的文件可能会留下，大小是 0 字节：那是文件选择框创建的。引擎分不清它是不是原来就有的，所以如果它仍然是空的，由网页来删掉。

## 它怎么工作

FFmpeg 负责读写封装格式和运行滤镜。只要浏览器做得到，就由 WebCodecs（浏览器自带的编解码接口）解码画面，再编码成 H.264；`src/codecs.js` 会拿这条流的具体参数去问浏览器。做不到，或者中途失败，就由 FFmpeg 接手。**它编码的 MPEG-4 Part 2 画面在桌面播放器里能放，在浏览器里放不了**：这份构建没有 H.264 编码器，因为 x264 是 GPL 许可。`encodedBy` 说明用的是哪一个。MPEG-4 Part 2 最多把一秒分成 65535 份，所以平均帧率是 3712500/148211 这种怪分数的片子，用的是放得下的最接近的帧率 19012/759；画面按时间填，不会因此越走越偏。凡是需要重新编码声音的导出（包括只转了画面、调低音量，不仅限于配乐或放大音量），浏览器支持时优先用 WebCodecs `AudioEncoder`（`src/sound-encoder.js`）编成 48 kHz 双声道 AAC-LC（单声道或 44.1 kHz 源片会转为 48 kHz 双声道），否则自动回退到 FFmpeg 的 `aac`（`twoloop`）；`soundBy` 说明实际由谁编码，未动声音的原样复制仍逐字节不变。

**颜色**：输出的画面是 8 位的 BT.601 或 BT.709，基色按文件写明的来，没写就当作 BT.709。HDR（HLG 和 PQ）会转成 BT.709，屏幕显示和导出都一样。由 FFmpeg 转换时，亮度和浏览器在普通屏幕上显示这种影片时一样：SDR 的白色（203 cd/m²）变成最大亮度的一半，也就是 255 里的 187，剩下的留给更亮的内容，最高到 1000 cd/m²。超出屏幕色域的鲜艳颜色会比浏览器里淡一些（浏览器是直接截断），亮到超出的部分则会稍微暗一些。

导出的文件在两处写明颜色标准：MP4 的盒子里，和画面自己的流头里。因为各家播放器看的地方不一样：Safari 只看盒子；Firefox 和 Mac 上的 Chrome 只看流头；其他系统上的 Chrome 先看流头。夹在原样复制的画面之间、要重编的那几张，写的和片子自己的流头一样，所以剪口两边颜色不会变。流头里什么都没写的 BT.601 片子，Firefox 本来就放不对，原样复制出来的也一样不对；用 `copy: 'never'` 导出就对了。

**实际由谁来做**，取决于浏览器，以及系统能解码什么；具体到某个文件，由 `media.plan` 说明。下面这些是在 `test/smoke.html` 上试过的：

| | Chrome 158、159 | Safari 27.2 | Firefox 162（Linux） |
|---|---|---|---|
| H.264、VP9 | 浏览器 | 浏览器 | 浏览器；不是 BT.709 的由 FFmpeg 来做（没写明颜色的，低于 720 行就算不是），因为 Firefox 转成 RGB 时，颜色是猜的；夹在原样复制的画面之间、要重编的那几张，也由 FFmpeg 来做 |
| HEVC | Mac 上是浏览器 | 浏览器 | FFmpeg |
| MPEG-4 Part 2 | FFmpeg | FFmpeg | FFmpeg |
| HEVC 的 HDR | Mac 上是浏览器 | 浏览器，8 位：在 255 级里最多差 7 | FFmpeg |
| VP9 的 HDR | 浏览器 | FFmpeg：浏览器给的画面不说明格式 | FFmpeg：浏览器给的是 8 位 RGB，有色带 |
| 编码成 H.264 | 浏览器 | 浏览器 | 浏览器，用 Baseline 档：别的档会打乱画面的顺序 |

**Safari 里也都能用**：装包、出画面、剪、导出，是在 Mac 的 Safari 27.2 里做的。播放是用鼠标点「播放」试的，用的是 macOS 27.2.1 和 27.3 自带的 WebKit（Safari 就是用它做的），不是 Safari 自己的窗口：示例的 1920x1080 片子每秒 30 张，放出来约 29 张，两台机器当时都在忙别的。4K 没有试。

还没有在任何手机或平板上试过，也没有试过 Windows 上的 Chrome。

**要多长时间**：一分钟 1920x1080、每秒 30 张的视频（H.264 加 AAC），调高饱和度，用 `bench/bench.mjs` 在 Chrome 159 里测了一次，机器是 Apple M5 Pro，当时还在忙别的：

| | 时间 | 比浏览器原来多用的内存 |
|---|---|---|
| 解码和编码都由浏览器做 | 12 秒 | 430 MiB |
| 都由 FFmpeg 做 | 132 秒 | 281 MiB |

**播放跟着声音的时钟走。** 没有点击过，或者没有声音设备时，Firefox 会让这个时钟停着，播放就一直是 `waiting`，直到停止它。

**显卡**：取画面、缩略图和播放时，用 WebGL 2 直接画浏览器解码出来的画面（`src/card.js`），不用复制到 FFmpeg 的内存里。每一段都需要改变尺寸、旋转倾斜或带背景模糊的导出（由浏览器解码并编码、非 Firefox、非 HDR、无画中画叠层）也会走显卡渲染，并用双缓冲 PBO 回读有限范围平面 I420 送给浏览器编码器；只要有任意片段保持原像素尺寸（包括原尺寸上的局部缩放），导出就留在 FFmpeg 滤镜里，以保留 4:2:0 细小彩色文字的锐度。两种方式的结果相同，只有舍入、改变尺寸时的锐利边缘，以及超出显示色域或高于 235 的调色亮部会有差别（显卡会像播放器一样裁到显示色域，FFmpeg 滤镜会保留到播放时）：位置、淡入淡出、动态叠图权重和颜色滤镜的表（`colourTables`）来自同一套规则（`src/edit.js`），和 FFmpeg 的 `lutyuv` 表逐字节一致。拼接几个文件时，显卡还会按这个包里的数值（`to_primaries`），把它们的基色（P3、BT.2020、欧洲的 BT.601）换成 BT.709 的。浏览器给出的 HDR 画面有的不带格式（比如在 Mac 上），这种先由浏览器的画布转成普通亮度，再由显卡来画（用于预览和播放）；导出用的也是画布转出来的画面。这些情况由 FFmpeg 的滤镜来做画面：由 FFmpeg 解码时；带格式的 HDR（以及全部 HDR 导出）；软件解码的 10/12 位画面；单个文件，而且基色是 BT.2020 或欧洲的 BT.601；没有 WebGL 2，或者它很慢，或者是由处理器代替显卡在算；以及显卡出错之后。`prefer: { draw: 'ffmpeg' }` 总是用滤镜，`draw: 'card'` 则不管什么样的 WebGL 2 都用（包括不改尺寸的导出）。预览和播放时最多有三张画面在等显卡：如果显卡比视频慢，交给它的活会在内存里无限堆积。所以手里有三张时，不再要新的，到时候已经迟了的就跳过。

取单张画面、播放和导出各有一个后台线程。在手机、平板、内存较小（`deviceMemory <= 4`）或以触控为主指针的设备上（桌面端缩小窗口或调高显示缩放不改变此模式），由浏览器解码时，播放和取单张画面可以交替使用同一个线程，
停下来取第一张画面时就省去了重新打开文件的时间。接着播放时，即使最后一张还没画完也能沿用画布，画完就释放那张图的纹理。如果空闲线程还留着 FFmpeg 解出的画面，播放前会先关闭它。导出时仍会关闭这两个空闲的线程。

**取单张画面占的内存**：浏览器的解码器，加上它为后面几张提前解出来的画面，可能占到一百兆字节。最后一张取完一秒后就放掉；开始播放或导出时立刻放掉。之后再取的第一张要从它前面的关键帧重新解码，所以会晚大约 10 到 120 毫秒。

有的文件没写自己有多长，比如浏览器录制的。`open` 会把这种文件从头到尾读一遍，找出最后的时间，但不解码。

`native/pion_ffmpeg_web.c` 原封不动地包含了原生包的 C 代码，所以 `src/ffmpeg.js` 里的 `Reader`，选项、时间和错误码都和 Pion 包一样。网页版能读 ASF（WMV 和 WMA），不能写。
跳过画面先读声音的 `Reader::read_sound` 只在原生包里有。

**损坏的文件**：解码不了的数据包，只损失它自己的画面或声音，后面继续；再也读不了的文件报 `file-gone`。如果中途画面的尺寸变了，或者声音的采样率、声道数变了，全部统一成开头的样子。

**已知的限制**

- 文件的声音里如果有很长一段空白（根本没有数据包），会在内存里一次做出整段静音，长度按剪好以后的算（半速就是两倍长）：30 分钟大约要 1 GB，60 分钟大约 2 GB，再长就可能以 `out-of-memory` 结束。
- 如果每一段都有淡入淡出（`fadeInUs`、`fadeOutUs`），超过大约 500 段就会失败：每个淡入或淡出是一个滤镜，而滤镜的数量有上限。

## 自己编译

在这个仓库的一份检出里，需要 curl、tar、xz、patch、make 和 Python 3：

```sh
sh build.sh          # 下载 emscripten 和 FFmpeg（版本固定，核对校验和），生成 dist/
python3 pack.py out  # 生成 release 里的文件：.tgz、.zip 和校验和
node serve.mjs       # http://localhost:8080，一个很简单的测试页
node --test test/*.test.mjs                      # 需要 Chrome、ffmpeg 和 ffprobe
sh ../../../scripts/web-check.sh                 # 对最近一次提交做同样的检查，只要几分钟；在 Mac 上还会跑 WebKit
node test/install.mjs video.mp4 --package out/ffmpeg-web-*.tgz   # 在 Chrome 里照“开始”一节做一遍
node bench/bench.mjs video.mp4 60 both           # 体积、加载时间、导出时间、内存
node bench/steps.mjs ../older-web                # 和那个版本相比，导出有没有变慢
```

## 许可证

这个包自己的代码是 MIT 许可（`LICENSE`）。**`dist/ffmpeg-core.wasm` 里有 FFmpeg，许可是 LGPL 2.1 或更高版本**（`dist/licenses/ffmpeg-LGPL-2.1.txt`）：`build.sh` 配置它时没有用 `--enable-gpl`，也没有用外部的库。`dist/licenses/` 里的其他文件，是 emscripten 加进去的部分的许可。

网页如果带着 `dist/` 发布，就必须说明自己使用了 LGPL 许可的 FFmpeg，附上这份许可的全文，并说明源码在哪里，让任何人都能编译一个改过的 FFmpeg 来替换它：

- FFmpeg 本身：<https://ffmpeg.org/releases/ffmpeg-8.1.4.tar.xz>，在这个包的 [release](https://github.com/AFK-surf/pion-native/releases/tag/ffmpeg_web-v0.3.18) 里也有一份。
- 改了什么：`patches/`，每个补丁都写明了改动的文件、日期、原因和对应的 FFmpeg 准确版本。
- `ffmpeg-core.wasm` 的其余部分和编译方法：[发布标签](https://github.com/AFK-surf/pion-native/tree/ffmpeg_web-v0.3.18/packages/ffmpeg/web)下的 `build.sh` 和 `native/`。
