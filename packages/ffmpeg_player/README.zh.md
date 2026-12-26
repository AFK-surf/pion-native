# ffmpeg_player

[English](README.md) · [完整接口清单：每个类型和函数的说明（英文）](API.md)

一个不带窗口的播放器：它负责读文件、解码、放声音，并告诉你现在该显示哪张画面。画面由你的程序来画，用什么画都行。它建在 [`ffmpeg`](../ffmpeg/README.zh.md)、[`ffmpeg_stream`](../ffmpeg_stream/README.zh.md) 和 [`audio_out`](../audio_out/README.zh.md) 上。

- **画面跟着声音走**：听到哪里，就显示哪里的画面。没有声音的片子按电脑的时钟走。
- **播放、暂停、跳转、变速**（0.25 到 4 倍，音调不变），还有音量、换音轨、字幕。
- **不会让窗口等**：除了 `open`，每个调用都马上返回，`close` 也是。读文件和解码都在单独的线程里。
- **片子可以来自文件、内存或网络**（`Feed`、HLS 和 DASH）。

**打算正式用之前先看这里：** 还没有人在 Windows 上试过，也没有在 Linux 的真声卡上试过。试过什么，见[最后一张表](#哪些平台真机试过)。

## 想做什么，用哪个

| 想做什么 | 用哪个 |
| --- | --- |
| 打开片子 | 文件用 `Player::open`，内存里的用 `Player::open_bytes` |
| 播放网络上的片子 | HLS 和 DASH 用 `Player::open_stream`；数据由你的程序去取，用 `Player::open_feed` |
| 播放、暂停 | `play`、`pause` |
| 现在该画什么 | `picture`：`New` 是新画面，`Unchanged` 是接着显示上一张，`Empty` 是还没有画面 |
| 下一次刷新屏幕时该画什么 | `picture`，把那个时刻填进 `at_mono_us` |
| 显示放到哪里、总长多少、是不是在等数据 | `state` |
| 跳转，比如用户在拖进度条 | `seek` |
| 变速、调音量 | `set_rate`、`set_volume` |
| 换音轨、显示字幕 | `select_audio`、`select_subtitles`，再用 `subtitle` 取现在该显示的字。`Feed` 和网络流不支持 |
| 画面比片子小 | `PlayerOptions` 里的 `width` 和 `height` |
| 没有声卡也能测试 | `PlayerOptions` 里的 `audio_out` 填 `AudioOut::open_fake`；或者 `audio_sink` 填 `FakeAudioOut`，它的时间是数出来的，不用真等 |

**还没有的**：

- 窗口：播放器给你的是内存里的 RGBA 画面
- iOS 和 Android，因为 `audio_out` 在那里不能放声音
- 让画面一直留在显存里。能用显卡解码时会用，但每张画面都要拷贝出来

## 从这里开始

先装好这些，每台电脑只要装一次。编译和运行都需要 FFmpeg 的库：

| 系统 | 要装什么 |
| --- | --- |
| Linux（Debian、Ubuntu） | `sudo apt update && sudo apt install git curl python3 build-essential procps libavfilter-dev libavformat-dev libavcodec-dev libswscale-dev libswresample-dev` |
| macOS，arm64 | `xcode-select --install`，再 `brew install ffmpeg`（[Homebrew](https://brew.sh)） |
| Windows，x86-64 | [MSYS2](https://www.msys2.org)，再在它的 UCRT64 窗口里运行 `pacman -S git python mingw-w64-ucrt-x86_64-gcc mingw-w64-ucrt-x86_64-ffmpeg`。还没有试过 |

1. 安装 [Pion](https://github.com/AFK-surf/pion)。它要先编译自己，大约一两分钟：

   ```sh
   git clone --depth 1 https://github.com/AFK-surf/pion
   (cd pion && sh scripts/install.sh)
   export PATH="$HOME/.pion/bin:$PATH"
   ```

2. 建一个项目，加上这个包。它不在默认的包索引里，所以要写明从哪里取：

   ```sh
   pionc init app
   cd app
   pionc add ffmpeg_player --registry https://github.com/AFK-surf/pion-native.git
   ```

3. 允许它和它用到的几个包编译自带的 C 代码：把下面这段加到 `pion.toml` 末尾。不加的话，每次构建都会以 `E_EXTERNAL_NATIVE_DENIED` 结束。

   ```toml
   [native]
   allow_deps = ["audio_out", "ffmpeg", "ffmpeg_player", "fs_ops"]
   ```

4. 把下面的程序放进 `src/main.pion`。它把一部片子从头放到尾，有声音，没有窗口，最后告诉你画面跟得怎么样：

   ```pion
   import "ffmpeg_player"

   /// Plays a film to its end, as a window would: it asks every 5 ms whether there is a new picture.
   fn play(world : World, path : String) -> Result[Unit, ffmpeg_player::PlayerError] {
     let p = ffmpeg_player::Player::open(path)?
     p.play()?
     let mut pictures = 0
     let mut sum = 0L
     let mut most = 0L
     while true {
       match p.picture_imm() {
         New(f) => {
           // Here a window hands `f.rgba` (`ImmBytes`, f.width x f.height) to the graphics card.
           let late = p.state().position_us - f.pts_us // how far the sound is ahead of this picture
           if pictures > 0 { // the first one is shown before the sound begins
             sum = sum + late
             if late > most { most = late }
           }
           pictures = pictures + 1
         }
         Unchanged => () // go on showing the last one
         Empty => () // nothing to show yet
       }
       match p.state().status {
         Ended => break
         Failed => break
         _ => sleep_ms(world, 5)
       }
     }
     let s = p.state()
     p.close()
     match s.error {
       Some(e) => return Err(e)
       None => ()
     }
     io_println(world, "played \{s.position_us / 1000L} ms of \{s.duration_us.unwrap_or(0L) / 1000L} ms")
     io_println(world, "\{pictures} pictures shown, \{s.dropped_frames} left out because they were late")
     if pictures > 1 {
       io_println(world, "the pictures came \{sum / (pictures - 1).to_int64() / 1000L} ms after their sound on average, \{most / 1000L} ms at most")
     }
     if s.no_audio_device {
       io_println(world, "there is no sound card here: it played in silence, in the same time")
     }
     Ok(())
   }

   pub fn main(world : World) -> Int {
     let args = world_args(world)
     if args.length() != 2 {
       io_eprintln(world, "usage: play FILM")
       return 2
     }
     match play(world, args[1]) {
       Ok(_) => 0
       Err(e) => {
         io_eprintln(world, args[1] + ": " + e.message())
         1
       }
     }
   }
   ```

5. 手边没有片子的话，下载一部。这是一段 52 秒的预告片，带声音，4 MB：

   ```sh
   curl -fL --retry 5 -o film.mp4 https://download.blender.org/durian/trailer/sintel_trailer-480p.mp4
   ```

6. 运行：

   ```sh
   pionc run . -- film.mp4
   ```

   在一台没有声卡的电脑上，打印的是：

   ```text
   played 52170 ms of 52208 ms
   1253 pictures shown, 0 left out because they were late
   the pictures came 2 ms after their sound on average, 5 ms at most
   there is no sound card here: it played in silence, in the same time
   ```

   这几个时间是按播放器自己的时钟算的，没有录下声音来核对。前面可能还有 FFmpeg 打印的 `Cannot load libcuda.so.1`：它找过 NVIDIA 显卡，没找到，就不用显卡解码，不影响播放。在 Mac 上可能会跳过几张画面：程序要求睡 5 毫秒，系统有时会让它睡久得多。真正的窗口不用睡，屏幕每次刷新时来取画面就行。

想让程序自带 FFmpeg，用户什么都不用装：见 `ffmpeg` 的[安装和许可证](../ffmpeg/README.zh.md#安装和许可证)。

## 用在窗口里

窗口每次画之前调一次 `picture_imm`，拿到 `New` 就把 `f.rgba`（零拷贝 `ImmBytes`，省去 4K 画面在主线程整份复制）交给显卡（只有在需要可变 `Bytes` 时才用 `picture`）。它从不等待，可以直接在窗口自己的线程里调，其他调用也一样。

- **来晚的画面会跳过。** 解码或颜色转换跟不上实时播放（或窗口切走一段时间没调 `picture`）时，过期画面会在转 RGBA 前直接跳过；落后超过 300 毫秒时丢弃非参考帧；可跳转的输入（`File` / `Bytes`）落后超过 600 毫秒时会直接跳到当前已到时间的最新关键帧（绝不跳到未来的关键帧，保证声音不断、落后量大致不超过一组关键帧；`Feed` 走非参考帧丢弃加转换前跳过）。跳过的帧计入 `dropped_frames`，片尾最后一张画面始终保留。
- **数据不够时**，`status` 是 `Buffering`，攒够 150 毫秒（`buffer_high_ms`）就自己接着放。有声音时只看声音缓冲，避免慢解码把声音拖停；纯画面流（`Feed` / `Stream`）缺画面时仍会进入 `Buffering`。
- **跳转**：连着跳很多次，只做最后一次。片子里能单独解码的画面如果相隔超过 2 秒，放文件时会先显示目标前面的那一张，准确的那张一解出来就换上。
- **放完时**，`status` 是 `Ended`，最后一张画面留着。这时再调 `play` 会从头放。
- **没有声卡**，或者声卡被拔掉，片子按原来的速度不出声地接着放，`no_audio_device` 为真。
- **片子坏了**，`status` 是 `Failed`，`error` 说明坏在什么时间。用 `seek` 可以跳过去接着放。
- `close` 会马上停住声音，再到单独的线程里放开声卡，因为 Mac 接着蓝牙耳机时，这一步可能要一两秒。

## 内存

解码好的画面在内存里排队，等着轮到自己：最多 128 MiB（`max_video_queue_bytes`），但不管多大，至少留两张。一张 4K 画面是 33 MB。

文件和内存里的片子由两个线程来读，一个读画面，一个读声音，谁也不用等谁。`Feed` 和网络流只有一个线程读；声音不够时，会让更多画面排队，上限不变。

## 哪些平台真机试过

| 系统 | 试过 | 没试过 |
| --- | --- | --- |
| Linux，x86-64 | [从这里开始](#从这里开始)的每一步，从空的 Debian 13 一直走到片子放完，没有声卡。CI 用假的声音设备跑这个包的测试 | 真声卡 |
| macOS，arm64 | 同样的步骤，用户目录是空的。一台真的 Mac（M5 Pro，macOS 27），用自带的扬声器放，FFmpeg 不是用 Homebrew 装的；还有 GitHub 的 macOS 15，那是虚拟机。1253 张画面里最多有 18 张来晚了。在真的 Mac 上查过：每一张都是因为程序本来只等 5 毫秒，系统却让它等了 40 多毫秒 | 蓝牙耳机 |
| Windows，x86-64 | | 全部 |

测试里放了十分钟的片子，时间是数出来的，没有真等，声音和画面相差始终在 40 毫秒以内。测试还包括跳转、变速、声音中间有空缺、声音来得晚或结束得早、HLS，以及坏掉的片子。没试过：4K 或 HDR 的片子、连放几个小时、真实服务器上的网络流，以及真的窗口。

## 许可证

本包是 MIT。它调用的 FFmpeg 有自己的许可证：见 `ffmpeg` 的[安装和许可证](../ffmpeg/README.zh.md#安装和许可证)。
