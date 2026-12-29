# audio_stems

[English](README.md) · [完整接口清单：每个类型和函数的签名与说明（英文）](API.md)

在用户自己的 Mac 上把音乐拆开：给一首歌，拿到人声和各种乐器，每样是一条单独的声音。用两个模型，在显卡上算，不用 Python，也不联网。

| 模型 | 拆出什么 | 按什么采样率工作 | 模型文件 |
| --- | --- | --- | --- |
| Leap Xe Vocal | `vocals`（人声）、`instrumental`（伴奏） | 44,100 Hz | 267 MB |
| SubRoformer Perceptual | `vocals`（人声）、`bass`（贝斯）、`drums`（鼓）、`other`（其余） | 48,000 Hz | 415 MB |

| 想做什么 | 用什么 |
| --- | --- |
| 不写程序，直接拆一首歌 | [`examples/stems`](#从这里开始) |
| 打开模型，看看是哪一个 | `Model::open`、`Model::info` |
| 开始 | `Model::start` |
| 送声音 | `Job::send`，`Job::wants_sound` 说要才送；最后调 `Job::end` |
| 取拆好的声音 | `Job::next` |
| 显示进度 | `Job::progress` |
| 停下 | `Job::cancel`，哪个线程都能调；`Job::close` 还会等引擎停下来 |

要用 Apple 芯片的 Mac，macOS 11 或更新。带这个包的程序也能编译到 Intel Mac、Linux、Windows、iOS 和 Android，只要在 `pion.toml` 里[多写两段](#用在自己的程序里)；在那些系统上，不管打开什么文件，`Model::open` 都返回 `Unsupported`。

## 从这里开始

1. 安装 [Pion](https://github.com/AFK-surf/pion)，之前先装好 Apple 的命令行工具（`xcode-select --install`）。大陆连 GitHub 常常超时，先设好 `https_proxy` 再开始。Pion 要先编译自己，大约一两分钟：

   ```sh
   git clone --depth 1 https://github.com/AFK-surf/pion
   (cd pion && sh scripts/install.sh)
   export PATH="$HOME/.pion/bin:$PATH"
   ```

2. 拿到这个仓库，程序就在里面：

   ```sh
   git clone --depth 1 https://github.com/AFK-surf/pion-native
   ```

3. 下载模型，两个都下，或只下想用的那个。它们不随这个包提供，原因见[许可](#许可)。连不上 `huggingface.co` 的话，把地址开头换成镜像 `https://hf-mirror.com`，后面不变；镜像是别人办的，下完请按[模型](#模型)里的 SHA-256 核对：

   ```sh
   curl -fL --retry 5 -o leap.ckpt https://huggingface.co/pcunwa/BS-Roformer-Leap/resolve/4e47d6662ae82eaa8b4ac4329fe66099a843b48e/Xe/bs_leap_xe_voc.ckpt
   curl -fL --retry 5 -o subroformer.safetensors https://huggingface.co/archimickey/SubRoformer/resolve/52aec5eb034f06b897421de603b09622d83a9548/checkpoints/subroformer_base_4stem_1400000_ema_perceptual_finetuned_200000.safetensors
   ```

4. 拆一首歌。FFmpeg 能读的文件都行，视频也行。FFmpeg 和引擎会自动下载，只有第一次要，共 10 MB：

   ```sh
   pionc run --release pion-native/packages/audio_stems/examples/stems -- song.mp3 out leap.ckpt subroformer.safetensors
   ```

现在 `out` 里有六个文件，每个都和原曲一样长：`leap-vocals.wav`、`leap-instrumental.wav`，以及 `subroformer-vocals.wav`、`subroformer-bass.wav`、`subroformer-drums.wav`、`subroformer-other.wav`。命令里只写一个模型，就只有它的那几个。文件存的是 32 位浮点数：拆出来的某一条可能比原曲还响，存成 16 位的话，最响的地方会被削平。

两个模型听的都是原曲。加上 `--chain`，SubRoformer 改听 `leap-instrumental.wav`，也就是先由 Leap 去掉人声，再从剩下的里面拆出贝斯、鼓和其余：

```sh
pionc run --release pion-native/packages/audio_stems/examples/stems -- --chain song.mp3 out leap.ckpt subroformer.safetensors
```

## 用在自己的程序里

它不在默认的包索引里，所以要写明从哪里取：

```sh
pionc add audio_stems --registry https://github.com/AFK-surf/pion-native.git
```

允许它编译自带的 C 代码、使用它的引擎：把下面这段加到 `pion.toml`。不加的话，每次构建都会以 `E_EXTERNAL_NATIVE_DENIED` 结束。

```toml
[native]
allow_deps = ["audio_stems"]
```

引擎只有 Apple 芯片的版本。程序还要编译到别的系统的话，把这一点写明，否则那边的构建会以 `E_PREBUILT_SELECT` 结束：

```toml
[link.dep.audio_stems]
prebuilt = "none"

[link.dep.audio_stems.arm64_apple]
prebuilt = "default"
```

用 `audio_stems::Model::open(path)` 打开模型，剩下的事一个线程就够：

```pion
/// Sends a sound through a model: asks `more` for the next piece of it, and hands on what comes out.
fn separate(
  model : audio_stems::Model,
  more : () -> Result[Option[Bytes], String],
  take : (audio_stems::Piece) -> Result[Unit, String],
) -> Result[Unit, String] {
  let job = of_model(model.start())?
  let mut has_ended = false
  while true {
    while !has_ended && job.wants_sound() {
      match more()? {
        Some(pcm) => of_model(job.send(pcm))?
        None => {
          of_model(job.end())?
          has_ended = true
        }
      }
    }
    match of_model(job.next())? {
      Piece(p) => take(p)?
      Nothing => ()
      End => break
    }
  }
  of_model(job.close())
}
```

`more` 一段一段地给出声音，每段多长都行，到结尾给 `None`。`take` 每次拿到一个 `Piece`：`p.stems` 里依次是 `model.info().stems` 中每个名字对应的一份 `Bytes`。`of_model` 把错误变成文字。完整程序在 [`examples/stems`](examples/stems/src/main.pion)，它能读各种音乐文件，写出 WAV。

## 声音

- 送进去和拿出来的都是 32 位浮点数，小端，左右声道交替。单声道的声音，左右各送一份。
- **采样率必须和模型的一样**（`model.info().sample_rate`）。不一样的要先转换，做法见下面。
- 每一条的采样数都和送进去的完全一样，起点也相同。
- `instrumental` 就是原声逐个采样减去 `vocals`，两者相加正好是原声。SubRoformer 的四条是各自算出来的，加起来和原声差一点点。
- Leap 每次给出 10 秒，SubRoformer 每次半秒。第一段出来之前，Leap 要先收到 20 秒声音（或者声音已经结束），SubRoformer 要 2 秒。
- 只在 `wants_sound` 说要的时候送，歌再长也不会多占内存。

用 `ffmpeg` 包按模型要的采样率读文件：

```pion
/// The sound of `path`, whatever it is in, as 32-bit floats in two channels, `rate` samples a second.
fn open_sound(path : String, rate : Int) -> Result[Sound, ffmpeg::FfmpegError] {
  let options = ffmpeg::ReadOptions::{ ..ffmpeg::read_options(), video: false, sample_format: ffmpeg::SampleFormat::F32 }
  let reader = ffmpeg::Reader::open(path, options)?
  let info = reader.info()?
  let stream = match info.audio {
    Some(i) => info.streams[i]
    None => return Err(ffmpeg::FfmpegError::NoStream)
  }
  let steps : Array[String] = []
  if stream.channels == 1 {
    steps.push("pan=stereo|c0=c0|c1=c0") // left to itself FFmpeg makes both 3 dB quieter
  } else if stream.channels > 2 {
    steps.push("aformat=channel_layouts=stereo")
  }
  if stream.sample_rate != rate {
    // Eight times as long as FFmpeg's usual filter, which already takes something away from 17 kHz on. This one leaves
    // 95 % of what the lower one of the two rates can hold as it is. FFmpeg counts `cutoff` from the new rate.
    let lower = if stream.sample_rate < rate { stream.sample_rate.to_double() / rate.to_double() } else { 1.0 }
    steps.push("aresample=\{rate}:filter_size=256:cutoff=\{0.975 * lower}:kaiser_beta=10")
  }
  let graph = ffmpeg::Filter::open(
    if steps.is_empty() { "anull" } else { steps.join(",") },
    [ffmpeg::audio_input(stream.sample_rate, stream.channels, sample_format=ffmpeg::SampleFormat::F32)],
    sample_format=ffmpeg::SampleFormat::F32,
  )?
  let us = info.duration_us.unwrap_or(0L)
  Ok(Sound::{ reader, graph, length: us / 1000L * rate.to_int64() / 1000L })
}
```

在 44,100 和 48,000 Hz 之间，不管往哪边转，这个滤波器都不会带来听得出的变化：20.5 kHz 以下起伏不到 0.0001 dB，折回来的杂音都在 −104 dB 以下。把声音一段段交出去的 `Sound::next` 在[同一个文件](examples/stems/src/sound.pion)里。

## 和作者自己的程序一致

拆出来的结果，就是作者自己的程序用 64 位计算时给出的结果：对比整个文件，差别最多是那一条声音的 0.002 %；几乎没有声音的那几条（−85 dB 以下）最多 0.01 %。每首歌怎么切段、怎么接回去，也和它们一样，所以没有接缝，结尾也不会缺。

那些程序默认用 32 位计算。遇到大约 16 kHz 以上没有内容的歌（很多压缩过的文件都这样），Leap 会把自己第一步的舍入误差放大成噪声，最多有人声的 3 %。这个包没有这种噪声。换成无损录音，几种算法的结果又都一致。全部数字和重新测量的办法见 [`bench/`](bench/README.md)。

## 要多久

| 拆一分钟音乐，在 | Leap | SubRoformer |
| --- | ---: | ---: |
| M5 Max，40 个显卡核心 | 17 秒 | 17 秒 |
| M5 Pro，20 个显卡核心 | 37 秒 | 40 秒 |
| M5 Pro，16 个显卡核心 | 43 秒 | 52 秒 |
| M4，10 个显卡核心 | **119 秒** | **92 秒** |

- **M4 比音乐本身还慢**：拆一分钟的音乐，Leap 要两分钟，SubRoformer 要一分半。M1、M2、M3 没有人测过。
- 这是整个程序的时间，从读文件到写完各条声音；测的时候这些 Mac 还在做别的事。
- 在 20 个显卡核心的 M5 Pro 上，算一段 Leap，PyTorch 要 1.7 倍的时间；算一段 SubRoformer，要 1.5 倍。
- 在一台 Mac 上**第一次运行**要多等 2 到 7 秒，只有这一次：系统在准备引擎用的显卡程序。
- 程序最多占用的内存：用 Leap 是 0.7 GB，用 SubRoformer 是 0.9 GB，两个一起用是 1.4 GB。
- 可以同时开几个任务。引擎不管是谁的，都一段一段地算，所以一起跑和一个接一个跑一样久。
- 引擎的库让程序增加 1.1 MB。

## 线程

每个任务在自己的线程里算。`Job::next` 会一直等到有结果，最多等 `timeout_ms`；写 `timeout_ms=0` 时不等，`send`、`wants_sound`、`progress` 和 `cancel` 也从不等。`Model::open` 要读完整个文件，最多几秒，所以有界面的程序请把它放到别的线程。`Job::close` 会等引擎停下来：在 M5 Pro 上最多 0.15 秒，在 M4 上最多 0.4 秒。

## 模型

| | 文件 | SHA-256 |
| --- | --- | --- |
| Leap Xe Vocal | `pcunwa/BS-Roformer-Leap` 的 [`Xe/bs_leap_xe_voc.ckpt`](https://huggingface.co/pcunwa/BS-Roformer-Leap/tree/4e47d6662ae82eaa8b4ac4329fe66099a843b48e/Xe) | `b739c1d2d87a81cd3dd3844ed9ad0bd678708c7a0a761a03a1aaff9af79a096d` |
| SubRoformer Perceptual | `archimickey/SubRoformer` 的 [`checkpoints/subroformer_base_4stem_1400000_ema_perceptual_finetuned_200000.safetensors`](https://huggingface.co/archimickey/SubRoformer/tree/52aec5eb034f06b897421de603b09622d83a9548/checkpoints) | `7b3a681353a343dd5248bc7cc9dff4bd99b0b1cff37ff2fe534ce01c0c63c9d8` |

- **不必信任模型文件。** `.ckpt` 其实是一段 Python 程序，用 PyTorch 打开时它什么都能做。这个包不运行它：只读出里面的数字清单，清单里允许出现的东西就那么几种，别的一概拒绝。
- 文件里网络的每个部分都要有，大小要对，不能多出别的，数字也都要是正常的数，SubRoformer 的滤波器还必须落在声音的频率范围内。没下完的，或者属于别的模型的，返回 `BadModel` 并说明原因。所以别人用同样的网络另外训练的模型也能打开，但效果如何，这里没试过。
- 用 16 位数字存的文件，以及别人提供的 GGUF 文件，都不收。

## 错误是什么意思

| | 意思 |
| --- | --- |
| `NoFile` | 没有这个文件、读不了，或者它不是普通文件 |
| `BadModel` | 不是这两个模型，或者缺了一部分、损坏了。文字里会说明 |
| `Unsupported` | 这台机器不是 Apple 芯片的 Mac |
| `NoGpu` | 显卡做不了，比如在虚拟机里 |
| `Engine` | 显卡中途放弃了，多半是内存不够 |
| `NoMemory` | 系统没有内存可给 |
| `InvalidArg` | 参数不可能成立：空路径、半个采样、不是数字的采样 |
| `Ended` | 调了 `end` 之后又送声音 |
| `Cancelled` | 调过 `cancel` |
| `Closed` | 别的线程正在关闭它 |
| `BadHandle` | 已经关闭了 |
| `TableFull` | 同时开着 64 个模型和任务 |
| `Other` | 这个版本不认识的数字 |

## 在哪些系统上试过

| 系统 | 试过 | 没试过 |
| --- | --- | --- |
| Mac，M5 Pro，macOS 27.2.1 和 27.3 | 用整个文件和作者的程序对比；两个模型在同一个程序里跑；和 `whisper` 在同一个进程里跑 | |
| Mac，M5 Max，macOS 27.0.1 | 用两个短文件和作者的程序对比，每个模型一个，采样率都和模型不同；两个模型在同一个程序里跑；一分钟音乐 | 更长的文件 |
| Mac，M4，macOS 27.2 | 和 M5 Max 上一样 | 更长的文件 |
| Mac，M1 到 M3 | 没有在真机上试过。它们在引擎里走的路和 M4 一样，这条路在 M5 Pro 上也和作者的程序对比过 | 全部 |
| macOS 11 到 26 | 按每个系统各自的 Metal 语言版本，引擎的显卡程序都能编译 | 在这些系统上运行 |
| Linux | 引擎以外的全部，引擎用一个假的代替 | 引擎：没有给它的 |
| Windows、iOS、Android、Intel Mac | 给每个系统都编译了一个小程序。在 Wine 和 Rosetta 下运行，它返回 `Unsupported`，正该如此 | 在真机上运行 |

CI 里没有哪台 Mac 的显卡能做这件事，所以它只测引擎以外的部分，引擎靠手工测（[办法](bench/README.md)）。

## 发布你的程序

```sh
pionc build --release -o dist/stems pion-native/packages/audio_stems/examples/stems
```

引擎的库、FFmpeg 的库和一个 `licenses/` 文件夹会放在程序旁边，要和程序一起发布，用户什么都不用装。模型不在里面。

## 许可

这个包是 MIT，引擎里的 ggml 也是。引擎的压缩包里有一个 `licenses/` 文件夹，要放进你程序的许可声明。

- **SubRoformer** 是 MIT，模型权重也是。
- **Leap Xe 没有写明许可。** 所以这个包不带它，也不转发，用它的程序也不能这么做：去问它的作者，或者让用户自己下载。

引擎运行时不加载任何代码，也不读环境变量。打开第一个模型时，它会给整个程序设一个：`AGX_RELAX_CDM_CTXSTORE_TIMEOUT`，免得 macOS 中途打断长时间占用显卡的计算。
