# whisper

[English](README.md) · [完整接口清单：每个类型和函数的签名与说明（英文）](API.md)

在用户自己的机器上把语音转成文字：给声音，拿到一句一句带时间的文字。直接调用 [whisper.cpp](https://github.com/ggml-org/whisper.cpp) 1.9.6，不需要 FFmpeg，只有下载模型时才联网。

| 想做什么 | 用什么 |
| --- | --- |
| 按名字拿模型 | `download_model`；要下多大，先问 `download_size` |
| 打开模型 | `Model::open` |
| 检查从别处来的模型 | `check_model` |
| 开始识别 | `Model::start`，设置放在 `Options` 里 |
| 送声音 | `Job::send`；不想等就用 `Job::try_send`；最后调 `Job::end` |
| 取句子 | `Job::next` |
| 显示进度 | `Job::progress` |
| 停下 | `Job::cancel`，哪个线程都能调；`Job::close` 还会等它的线程结束 |

| 系统 | 用什么算 | 程序增加多少 |
| --- | --- | --- |
| macOS，arm64 | Metal，不能用时用 CPU | 3.7 MB |
| iOS，arm64 | Metal，不能用时用 CPU | 3.6 MB |
| Windows，x86-64 | CPU | 5.5 MB |
| Linux，x86-64 | CPU | 2.6 MB |
| Linux，arm64 | CPU | 2.2 MB |
| Android，arm64 | CPU | 2.0 MB |

没有给 Intel 芯片 Mac 的库。模型文件另算。

## 从这里开始

先装好这些，每台电脑只要装一次：

| 系统 | 要装什么 |
| --- | --- |
| Linux（Debian、Ubuntu） | `sudo apt update && sudo apt install git curl python3 build-essential procps` |
| macOS，arm64 | `xcode-select --install` |
| Windows，x86-64 | [MSYS2](https://www.msys2.org)，再在它的 UCRT64 窗口里运行 `pacman -S git python mingw-w64-ucrt-x86_64-gcc` |

1. 安装 [Pion](https://github.com/AFK-surf/pion)。大陆连 GitHub 常常超时，装 `pionc`、`pionc add` 和第一次编译都要连它，先设好 `https_proxy` 再开始。它要先编译自己，大约一两分钟：

   ```sh
   git clone --depth 1 https://github.com/AFK-surf/pion
   (cd pion && sh scripts/install.sh)
   export PATH="$HOME/.pion/bin:$PATH"
   ```

2. 建一个项目，加上这个包。它不在默认的包索引里，所以要写明从哪里取：

   ```sh
   pionc init app
   cd app
   pionc add whisper --registry https://github.com/AFK-surf/pion-native.git
   ```

3. 允许它编译自带的 C 代码、使用它的引擎：把下面这段加到 `pion.toml` 末尾。不加的话，每次构建都会以 `E_EXTERNAL_NATIVE_DENIED` 结束。

   ```toml
   [native]
   allow_deps = ["whisper"]
   ```

4. 把下面的程序放进 `src/main.pion`。它把一个 WAV 文件里说的话打印出来，每句都带时间：

   ```pion
   import "whisper"

   /// The samples of a WAV file with 16,000 samples a second, one channel and 16 bits.
   fn samples(wav : Bytes) -> Result[Bytes, String] {
     if wav.length() < 12 || wav.slice(0, 4).to_string() != "RIFF" {
       return Err("this is no WAV file")
     }
     let mut at = 12 // a WAV file is a row of parts: a name, a length, what is in it
     let mut right = false
     while at + 8 <= wav.length() {
       let name = wav.slice(at, at + 4).to_string()
       let size = wav.read_u32_le(at + 4).to_int64()
       let left = (wav.length() - at - 8).to_int64()
       let length = if size < left { size.to_int() } else { left.to_int() }
       if name == "fmt " && length >= 16 {
         right = wav.read_u16_le(at + 8).to_int() == 1 && wav.read_u16_le(at + 10).to_int() == 1 && wav.read_u32_le(at + 12).to_int64() == 16000L && wav.read_u16_le(at + 22).to_int() == 16
       }
       if name == "data" {
         return if right { Ok(wav.slice(at + 8, at + 8 + length / 2 * 2)) } else { Err("the sound has to be 16,000 Hz, one channel, 16 bits") }
       }
       if size > left { break }
       at = at + 8 + length + length % 2
     }
     Err("no sound in this file")
   }

   fn hear(world : World, model_file : String, pcm : Bytes) -> Result[Unit, whisper::WhisperError] {
     let model = whisper::Model::open(model_file)?
     let job = model.start(whisper::options())?
     job.send(pcm)?
     job.end()?
     while true {
       match job.next()? {
         Sentence(s) => io_println(world, "\{s.start_us / 1000L} ms to \{s.end_us / 1000L} ms: \{s.text}")
         Nothing => ()
         End => break
       }
     }
     job.close()?
     model.close()
   }

   pub fn main(world : World) -> Int {
     let args = world_args(world)
     if args.length() != 3 {
       io_eprintln(world, "usage: hear MODEL SOUND.wav")
       return 2
     }
     let wav = match fs_read_bytes(world, args[2]) {
       Ok(b) => b
       Err(e) => {
         io_eprintln(world, args[2] + ": " + e)
         return 1
       }
     }
     let pcm = match samples(wav) {
       Ok(p) => p
       Err(e) => {
         io_eprintln(world, args[2] + ": " + e)
         return 1
       }
     }
     // It comes over the network the first time, and is there from then on.
     match whisper::download_size(world, args[1]) {
       Ok(0L) | Err(_) => ()
       Ok(bytes) => io_eprintln(world, "loading \{bytes / 1000000L} MB down")
     }
     let model = match whisper::download_model(world, args[1]) {
       Ok(path) => path
       Err(e) => {
         io_eprintln(world, args[1] + ": " + e.message())
         return 1
       }
     }
     match hear(world, model, pcm) {
       Ok(_) => 0
       Err(e) => {
         io_eprintln(world, e.message())
         1
       }
     }
   }
   ```

5. 下载一段声音。`jfk.wav` 是 11 秒的英语演讲：

   ```sh
   curl -fLO --retry 5 https://cdn.jsdelivr.net/gh/ggml-org/whisper.cpp@96ec4d9823e9d0211944172da35f9f29134af990/samples/jfk.wav
   ```

6. 运行。第一次运行时，`pionc` 还会下载你这个系统用的引擎，也就是编译成库的 whisper.cpp，大约 1 MB，并核对它的 SHA-256；你的程序会下载要用的[模型](#模型)，试用的话 `tiny-q5_1`（32 MB）就够：

   ```sh
   pionc run . -- tiny-q5_1 jfk.wav
   ```

   会打印（换一种处理器，标点和时间可能差一点）：

   ```text
   0 ms to 10600 ms: And so my fellow Americans, ask not what your country can do for you, ask what you can do for your country.
   ```

想听自己的文件，先转成这样的 WAV，比如用 `ffmpeg` 程序：

```sh
ffmpeg -i film.mp4 -ar 16000 -ac 1 -c:a pcm_s16le sound.wav
```

程序自己读出片子的声音，见[给片子配字幕](#给片子配字幕)。识别中文，见[中文](#中文)。

## 发布你的程序

```sh
pionc build -o dist/hear .
```

引擎的库和一个 `licenses/` 文件夹会放在程序旁边，要和程序一起发布，用户什么都不用装。

- **iOS**：`pionc` 不会把 framework 放进 App，所以[引擎](engine/README.md)要由你的项目自己带，并写明：

  ```toml
  [link.dep.whisper.ios]
  prebuilt = "none"
  ```

- **去掉 `.ios` 的同一行**，用于在所有系统上都自带引擎的程序。
- **从 0.1.0 升级**：`pionc` 要 2026 年 12 月 24 日或之后的，更早的不认识新写法也不会说，链接时才报找不到 `whisper_engine`。然后删掉 `pion.toml` 里给 `whisper-libs` 写的 `search_paths` 和 `rpaths`，以及你拷到程序旁边的库。

## 下载模型

`download_model` 给出模型文件的路径，直接交给 `Model::open`。第一次从 Hugging Face 下载，以后文件就在本地，不再需要网络。同一个用户的所有程序共用这些文件，放在系统缓存目录的 `pion-whisper` 里；也可以用 `dir` 指定别的文件夹。

模型小的 32 MB，大的 3.1 GB，下载前先问用户：

```pion
/// The file of a model. Asks before it loads anything down, and tells how far it is.
fn model_file(world : World, name : String, may_load : (Int64) -> Bool) -> Result[Option[String], whisper::DownloadError] {
  let bytes = whisper::download_size(world, name)? // needs no network; 0: the model is there
  if bytes > 0L && !may_load(bytes) {
    return Ok(None)
  }
  let shown = [0L]
  let path = whisper::download_model(world, name, on_progress=fn(have, all) {
    let percent = have * 100L / all
    if percent > shown[0] {
      shown[0] = percent
      io_eprintln(world, "\{percent}%")
    }
  })?
  Ok(Some(path))
}
```

- **下完会核对** SHA-256，不对就删掉并报错。所以不必信任服务器。
- **连不上 Hugging Face 时**（在中国大陆多半连不上），等 5 秒就自己改从国内常用的镜像 <https://hf-mirror.com> 接着下，不用设置。这个镜像是别人办的，它也会看到用户的 IP 地址。换到镜像时会调用 `on_mirror`，可以在这里告诉用户。写了 `from` 就只用写的那个：`from="https://hf-mirror.com/ggerganov/whisper.cpp/resolve/main"` 直接走镜像，`from=whisper::MODELS_URL` 只用 Hugging Face，也可以填自己的服务器，只要文件相同。
- **断线了接着下**：只要还有数据来，它自己会继续；否则下次调用从断的地方接着下。别的线程可以用 `stop` 叫停，已经下好的部分同样留着。
- **两个程序同时要同一个模型**，只下一次，另一个等着。
- **它会一直等到下完**，有界面的程序请放到单独的线程里。
- 系统或环境变量里设了代理，它会用。
- **开了沙盒的 Mac 应用**要有 `com.apple.security.network.client` 这项权限。
- **Android**：用 `dir` 指定应用自己的文件夹，申请 `INTERNET` 权限，并把 `JavaVM` 交给 `tls::tls_android_set_jvm` 一次，Pion 的 HTTPS 要靠它。
- 用 `delete_model` 腾出空间。`Model::open` 说这样的文件 `Damaged` 时，也是先删再重新下。

## 给片子配字幕

用 `ffmpeg` 包读出片子的声音：

```pion
/// What is said in a film, as subtitles.
fn hear(path : String, model_file : String, language : String) -> Result[Array[ffmpeg::Cue], String] {
  let model = speech(whisper::Model::open(model_file))? // a damaged or another file ends here
  let job = speech(model.start(whisper::Options::{ ..whisper::options(), language, simplified: true }))?
  // 16,000 samples a second in one channel, whatever the film has.
  let options = ffmpeg::ReadOptions::{ ..ffmpeg::read_options(), video: false, sample_rate: 16000, channels: 1 }
  let reader = film(ffmpeg::Reader::open(path, options))?
  let mut begin = -1L // the sound of a film may start a little after its pictures
  while true {
    match film(reader.read_frame())? {
      Some(Audio(a)) => {
        if begin < 0L {
          begin = a.pts_us
        }
        speech(job.send(a.pcm))? // waits while two minutes of sound are still to be heard
      }
      Some(_) => ()
      None => break
    }
  }
  film(reader.close())?
  speech(job.end())?
  let cues : Array[ffmpeg::Cue] = []
  while true {
    match speech(job.next())? {
      Sentence(s) => cues.push(ffmpeg::cue(begin + s.start_us, begin + s.end_us, s.text))
      Nothing => ()
      End => break
    }
  }
  Ok(cues)
}
```

拿到的就是 `ffmpeg` 自己的字幕，可以存成 `.srt`，也可以画进画面：

```pion
fn subtitle(from : String, model : String, language : String, to : String) -> Result[Int, String] {
  let cues = hear(from, model, language)?
  film(ffmpeg::write_subtitles(to + ".srt", cues))?
  burn(from, to + ".srt", to)?
  Ok(cues.length())
}
```

完整程序在 [`e2e/docs`](e2e/docs/src/main.pion)：里面还有 `film` 和 `speech`（把两个包的错误变成文字），以及 `burn`（把字幕画进画面）。

要把字幕画进画面，程序得换用[能画字的那份 FFmpeg](../ffmpeg/README.zh.md#带哪一份-ffmpeg)：像[这个程序](e2e/docs/pion.toml)那样，在 `pion.toml` 里加两行就行，不用另外安装。字用[系统里的字体](../ffmpeg/README.zh.md#字幕用哪个字体)来画。只读声音、只存 `.srt` 不用改。

## 声音

- 每秒 16,000 个采样，单声道，16 位有符号整数，小端。每次送多长都行。
- 每次听两分钟，所以送满两分钟，或者调了 `end` 之后，才会有第一批句子。跨在两段之间的话会整句重听，不会断开，也不会重复。
- 已经有两分钟声音在排队时，`send` 会等。它从不等 `next`：句子存多少都行，所以一个线程可以先送完，再慢慢取。
- 时间从送进来的第一个采样算起，单位是微秒，不倒退，也不重叠。Whisper 自己的时间大约准到半秒。
- 没人说话的地方，Whisper 会编出字来。完全安静处（低于 -60 dB）的句子会丢掉，声音最后一瞬间冒出来的长句也会丢掉；有音乐或噪声的地方，可能还会留下一些。

## 线程

每个任务在自己的线程里识别。`send`、`next` 和 `close` 可能会等；`try_send`、`timeout_ms=0` 的 `next`、`progress` 和 `cancel` 从不等，可以用在不能卡住的地方，比如 `aio` 的循环里。`Model::open` 要把整个文件读两遍，这时应该放到别的线程。

一个程序在 Mac 上第一次打开模型时，系统要翻译显卡用的代码，大约 5 秒，写了 `gpu=false` 也一样。结果系统会留着，以后再打开 `tiny-q5_1` 只要 0.1 秒。

`threads` 是引擎用几个线程来算。默认是 CPU 能同时跑的线程数的一半，最少 1 个，最多 4 个。只听一段时这样正好；**用显卡听时（Mac 上不写 `gpu=false` 就是用显卡），不管同时几段都别改**，线程少了反而慢。**用 CPU 同时听几段时（比如在服务器上），把核分给它们**：8 个核同时听 4 段，每段用 2 个线程；听 8 段或更多，每段用 1 个。要事先知道会有几段才划算：一个任务的线程数从头到尾不变，只分到 1 个的，别人听完空出来的核它也用不上。线程比核多，也只是慢一些：要等别人的线程会去睡，不占着核。

| 每段是一分钟中文，用 `base`，8 核的 Linux | 每段 1 个线程 | 每段 2 个线程 | 每段 4 个线程 |
| --- | --- | --- | --- |
| 1 段 | 12.5 秒 | 6.9 秒 | 4.2 秒 |
| 同时 2 段 | 12.5 秒 | 7.2 秒 | 4.5 秒 |
| 同时 4 段 | 13.6 秒 | 8.1 秒 | 9.6 秒 |
| 同时 8 段 | 14.8 秒 | 17.1 秒 | 18.7 秒 |

在 x86-64 上，库里有两份计算代码，分别给有 AVX2 和没有 AVX2 的 CPU，加载时选一份。没有 AVX2 大约慢九倍。

## 模型

认得 <https://huggingface.co/ggerganov/whisper.cpp> 上的这 33 个文件，按 SHA-256 核对。`large-v3-turbo` 听得几乎和 `large-v3` 一样好，而且快得多，但不会翻译。

| 模型 | 完整 | `-q8_0` | `-q5_1` 或 `-q5_0` | 只懂英文的 |
| --- | --- | --- | --- | --- |
| `tiny` | 78 MB | 44 MB | 32 MB | `tiny.en` |
| `base` | 148 MB | 82 MB | 60 MB | `base.en` |
| `small` | 488 MB | 264 MB | 190 MB | `small.en` |
| `medium` | 1.5 GB | 823 MB | 539 MB | `medium.en` |
| `large-v3-turbo` | 1.6 GB | 874 MB | 574 MB | |
| `large-v3` | 3.1 GB | | 1.1 GB | |
| `large-v2` | 3.1 GB | 1.7 GB | 1.1 GB | |
| `large-v1` | 3.1 GB | | | |

模型先检查，再交给引擎，因为 whisper.cpp 自己遇到坏模型会让整个进程退出，缺了一截也会照常往下跑：

- **默认**只收认得的文件。被改过或缺了一截的，返回 `Damaged` 或 `UnknownModel`；别的文件返回 `NotAModel`。
- **`other=true`** 也收你自己训练或转换的模型。各项数字必须是 Whisper 模型该有的，每个部分出现一次，形状正确，没有无穷大之类的数，结尾之后也没有多余的东西。至于它写出什么，就看做模型的人了。

## 中文

Whisper 写简体还是繁体全凭它自己，一部片子里常常混着来。设 `simplified: true`，每句都会变成简体，用的是 [OpenCC](https://github.com/BYVoid/OpenCC) 的对照表：先按词转（乾坤不变），再按字转。语言也请写明：`language: "zh"`，这样 Whisper 自己也会倾向于写简体、加标点。`simplified` 不改动别的语言，日文的汉字保持原样。

听中文用 `large-v3-turbo-q5_0`。最低从 `small` 起步，它的同音错字不少。下面是三个模型听同一段 5 秒公开录音的结果，原话是「欢迎大家来体验达摩院推出的语音识别模型。」：

| 模型 | 大小 | 听出来的（错字加粗） | Mac，M5 Pro | 云上 4 核 CPU |
|---|---|---|---|---|
| `tiny-q5_1` | 32 MB | 欢迎大家来体验**打**摩**袁**推出的**与石**别模型。 | 1 秒 | 9 秒 |
| `small-q5_1` | 190 MB | 欢迎大家来体验**打摸**院推出的语音识别模型。 | 2 秒 | 50 秒 |
| `large-v3-turbo-q5_0` | 574 MB | 欢迎大家来体验达摩院推出的语音识别模型。 | 4 秒 | 92 秒 |

后两列是听一分钟声音要用的秒数，包括载入模型，用一段 70 秒的讲课录音量的。Mac 用上了显卡；云上那台是 Intel Xeon 8370C，没有显卡，`large-v3-turbo-q5_0` 在上面比人说话还慢。

只试了这两段录音，不能当错误率看。讲课那段也是 `large-v3-turbo-q5_0` 好得多，句子完整，有标点，但同一个名字前面写成昌学卡，后面写成仓学卡。人名和专名请自己核对。

## 错误是什么意思

| | 意思 |
| --- | --- |
| `NoFile` | 没有这个文件、读不了，或者不是普通文件 |
| `NotAModel` | 这是别的文件，或者是不支持的模型种类 |
| `Damaged` | 模型缺了或错了一部分，请重新下载 |
| `UnknownModel` | 模型本身没坏，但不是认得的那几个：用 `other=true` 放行 |
| `Language` | 没有这种语言，或者模型只懂英文 |
| `Cancelled` | 调过 `cancel` |
| `Ended` | `end` 之后又送了声音 |
| `Closed` | 别的线程正在关它 |
| `BadHandle` | 已经关了 |
| `InvalidArg` | 参数不对：半个采样、超过 256 个线程 |
| `TableFull` | 同时开了 64 个模型和任务 |
| `NoMemory` | 系统没有内存了 |
| `Engine` | 引擎放弃了，多半是内存不够 |
| `Unsupported` | 引擎库和这个包不是同一个版本 |
| `Other` | 这个版本不认识的数字 |

`download_model` 的错误：

| | 意思 |
| --- | --- |
| `NoSuchModel` | `known_models()` 里没有这个名字 |
| `Network` | 连不上，或者断了。已经下好的部分留着 |
| `Refused` | 服务器拒绝了，附 HTTP 状态码 |
| `Disk` | 文件夹写不进去，或者磁盘满了。磁盘满之前下好的部分留着，可以用 `delete_model` 删掉 |
| `Damaged` | 下来的不是这个模型，已经删掉 |
| `Cancelled` | 用过 `stop`。已经下好的部分留着 |

## 哪些平台真机试过

| 系统 | 试过 | 没试过 |
| --- | --- | --- |
| Linux，x86-64 | [从这里开始](#从这里开始)的每一步，从空的 Debian 13 一直走到打印出句子。CI 用 `tiny-q5_1` 识别，并做出带字幕的片子 | 显卡：那里不用显卡 |
| Linux，arm64 | CI 用 `tiny-q5_1` 识别，从 C 调用 | 从 Pion 调用 |
| macOS，arm64 | 同样的步骤，用户目录是空的：在真的 Mac（M5 Pro，macOS 27）上，也在 GitHub 的 macOS 15 上，那是虚拟机。CI 也在那里识别 | |
| Windows，x86-64 | 在 Windows Server 2022 的 MSYS2（GCC 16.2）里，从空目录走完了[从这里开始](#从这里开始)的每一步。CI 用 `tiny-q5_1` 跑 Pion 示例 | |
| iOS、Android | 库编译出来了 | 识别任何声音，真机和模拟器都没有 |

CI 识别的是一段 11 秒的英语录音。下载模型在 Linux、macOS 和 Windows 的 CI 上都试过，对面是一个会断线、会拒绝、会给错文件的本机服务器。

## 许可

本包是 MIT。引擎里有 whisper.cpp（MIT）；它的压缩包里有 `licenses/`，内容要放进你程序的许可声明。简体对照表来自 OpenCC（Apache-2.0，[`native/OpenCC-LICENSE.txt`](native/OpenCC-LICENSE.txt)）。OpenAI 的模型是 MIT。

引擎运行时不加载任何代码，也不读环境变量。
