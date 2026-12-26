# whisper

[English](README.md) · [完整接口清单：每个类型和函数的签名与说明（英文）](API.md)

在用户自己的机器上把语音转成文字：给声音，拿到一句一句带时间的文字。直接调用 [whisper.cpp](https://github.com/ggml-org/whisper.cpp) 1.9.6，不需要 FFmpeg，也不联网。

| 想做什么 | 用什么 |
| --- | --- |
| 打开模型 | `Model::open` |
| 检查刚下载好的模型 | `check_model` |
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

## 开始

1. 把包加进项目：

   ```sh
   pionc add whisper --registry https://github.com/AFK-surf/pion-native.git
   ```

2. 取引擎，这是一个要随程序一起发布的库。`fetch.sh` 在本包的 [`engine/`](engine/README.md) 里，下载后会核对校验值：

   ```sh
   sh engine/fetch.sh linux-x86_64 whisper-libs
   ```

3. 在 `pion.toml` 末尾写明，并把库放进程序旁边的 `lib/`（Windows 上直接放在程序旁边）：

   ```toml
   [native]
   allow_deps = ["whisper"]

   [link.linux]
   search_paths = ["whisper-libs/lib"]
   rpaths = ["$ORIGIN/lib"]

   [link.macos]
   search_paths = ["whisper-libs/lib"]
   rpaths = ["@executable_path/lib"]

   [link.windows]
   search_paths = ["whisper-libs/lib"]
   ```

4. 下载一个[模型](#模型)。试用的话 `tiny-q5_1` 就够：

   ```sh
   curl -LO https://huggingface.co/ggerganov/whisper.cpp/resolve/main/ggml-tiny-q5_1.bin
   ```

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
  burn(from, to + ".srt", to)? // `to` is absolute: a filter opens no other path
  Ok(cues.length())
}
```

完整程序在 [`e2e/docs`](e2e/docs/src/main.pion)：里面还有 `film` 和 `speech`（把两个包的错误变成文字），以及 `burn`（把字幕画进画面）。

## 声音

- 每秒 16,000 个采样，单声道，16 位有符号整数，小端。每次送多长都行。
- 每次听两分钟，所以送满两分钟，或者调了 `end` 之后，才会有第一批句子。跨在两段之间的话会整句重听，不会断开，也不会重复。
- 已经有两分钟声音在排队时，`send` 会等。它从不等 `next`：句子存多少都行，所以一个线程可以先送完，再慢慢取。
- 时间从送进来的第一个采样算起，单位是微秒，不倒退，也不重叠。Whisper 自己的时间大约准到半秒。
- 没人说话的地方，Whisper 会编出字来。完全安静处（低于 -60 dB）的句子会丢掉，声音最后一瞬间冒出来的长句也会丢掉；有音乐或噪声的地方，可能还会留下一些。

## 线程

每个任务在自己的线程里识别。`send`、`next` 和 `close` 可能会等；`try_send`、`timeout_ms=0` 的 `next`、`progress` 和 `cancel` 从不等，可以用在不能卡住的地方，比如 `aio` 的循环里。`Model::open` 要把整个文件读两遍，这时应该放到别的线程。

一个程序在 Mac 上第一次打开模型时，系统要翻译显卡用的代码，大约 5 秒，写了 `gpu=false` 也一样。结果系统会留着，以后再打开 `tiny-q5_1` 只要 0.1 秒。

`threads` 是引擎用几个线程来算。默认是 CPU 能同时跑的线程数的一半，最少 1 个，最多 4 个。**不要占满**：每个线程都要等最慢的那个，机器上只要还有别的事，就可能慢九倍：

| 用 `base` 听一分钟中文 | 秒 |
| --- | --- |
| 15 核的 Mac，4 个线程 | 0.8 |
| 同一台，15 个线程 | 7.3 |
| 4 核的 Linux，2 个线程 | 5.0 |
| 同一台，4 个线程 | 超过 100，没等它跑完 |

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

`base` 听中文错字很多，请用 `small` 或更大的。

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

## 许可

本包是 MIT。引擎里有 whisper.cpp（MIT）；它的压缩包里有 `licenses/`，内容要放进你程序的许可声明。简体对照表来自 OpenCC（Apache-2.0，[`native/OpenCC-LICENSE.txt`](native/OpenCC-LICENSE.txt)）。OpenAI 的模型是 MIT。

引擎运行时不加载任何代码，也不读环境变量。
