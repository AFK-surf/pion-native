# ffmpeg_player

[English](README.md) · [完整接口清单：每个类型和函数的说明（英文）](API.md)

一个不带窗口的播放器：它负责读文件、解码、放声音，并告诉你现在该显示哪张画面。画面由你的程序来画，用什么画都行。它建在 [`ffmpeg`](../ffmpeg/README.zh.md)、[`ffmpeg_stream`](../ffmpeg_stream/README.zh.md) 和 [`audio_out`](../audio_out/README.zh.md) 上。

- **画面跟着声音走**：听到哪里，就显示哪里的画面。没有声音的片子按电脑的时钟走。
- **播放、暂停、跳转、变速**（0.25 到 4 倍，音调不变），还有音量、换音轨、字幕。
- **不会让窗口等**：除了 `open`，每个调用都马上返回，`close` 也是。读文件和解码都在单独的线程里。
- **片子可以来自文件、内存或网络**（`Feed`、HLS 和 DASH）。

**打算正式用之前先看这里：** 在 Windows 和 Linux 上，只在没有声卡的机器上试过。试过什么，见[最后一张表](#哪些平台真机试过)。

## 想做什么，用哪个

| 想做什么 | 用哪个 |
| --- | --- |
| 打开片子 | 文件用 `Player::open`，内存里的用 `Player::open_bytes` / `Player::open_imm` |
| 播放网络上的片子 | HLS 和 DASH 用 `Player::open_stream`；数据由你的程序去取，用 `Player::open_feed` |
| 播放、暂停 | `play`、`pause` |
| 现在该画什么 | `picture`：`New` 是新画面，`Unchanged` 是接着显示上一张，`Empty` 是还没有画面 |
| 下一次刷新屏幕时该画什么 | `picture`，把那个时刻填进 `at_mono_us` |
| 放 4K 或 HDR 的片子，画面不拷贝（macOS） | `PlayerOptions` 里的 `surfaces`，再用 [`picture_decoded`](#4k-和-hdr画面留在显存里) 代替 `picture` |
| 显示放到哪里、总长多少、是不是在等数据 | `state` |
| 跳转，比如用户在拖进度条 | `seek` |
| 变速、调音量 | `set_rate`、`set_volume` |
| 换音轨、显示字幕 | `select_audio`、`select_subtitles`，再用 `subtitle` 取现在该显示的字。`Feed` 和网络流不支持 |
| 画面比片子小 | `PlayerOptions` 里的 `width` 和 `height` |
| 没有声卡也能测试 | `PlayerOptions` 里的 `audio_out` 填 `AudioOut::open_fake`；或者 `audio_sink` 填 `FakeAudioOut`，它的时间是数出来的，不用真等 |

**还没有的**：

- 窗口：播放器把画面交给你，显示是你的程序的事
- iOS 和 Android，因为 `audio_out` 在那里不能放声音
- 在 Linux 和 Windows 上让画面留在显存里。那里能用显卡解码时会用，但每张画面都要拷贝出来

## 从这里开始

先装好这些，每台电脑只要装一次。FFmpeg 不用装，包里自带：

| 系统 | 要装什么 |
| --- | --- |
| Linux（Debian、Ubuntu） | `sudo apt update && sudo apt install git curl python3 build-essential procps` |
| macOS，arm64 | `xcode-select --install` |
| Windows，x86-64 | [MSYS2](https://www.msys2.org)，再在它的 UCRT64 窗口里运行 `pacman -S git python mingw-w64-ucrt-x86_64-gcc` |

1. 安装 [Pion](https://github.com/AFK-surf/pion)。大陆连 GitHub 常常超时，装 `pionc`、`pionc add` 和第一次编译都要连它，先设好 `https_proxy` 再开始；只有 FFmpeg 那个包下不来时，见[`ffmpeg` 说明里的「下载不下来的时候」](../ffmpeg/README.zh.md#下载不下来的时候)。它要先编译自己，大约一两分钟：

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

   这几个时间是按播放器自己的时钟算的，没有录下声音来核对。在 Mac 上请从终端里运行，这样每张画面都会放出来。由后台服务启动的程序（比如 CI 任务）可能会跳过几张：它只要求睡 5 毫秒，macOS 有时却让它睡 40 多毫秒。真正的窗口不用睡，屏幕每次刷新时来取画面就行。

你的用户也什么都不用装：编译出来的程序旁边就放着 FFmpeg，把它们一起发给用户就行。具体怎么发，以及怎么改用系统里的 FFmpeg，见 `ffmpeg` 的[安装和许可证](../ffmpeg/README.zh.md#安装和许可证)。

## 用在窗口里

窗口每次画之前调一次 `picture_imm`，拿到 `New` 就把 `f.rgba`（零拷贝 `ImmBytes`，省去 4K 画面在主线程整份复制）交给显卡（只有在需要可变 `Bytes` 时才用 `picture`）。它从不等待，可以直接在窗口自己的线程里调，其他调用也一样。

- **来晚的画面会跳过。** 解码或颜色转换跟不上实时播放（或窗口切走一段时间没调 `picture`）时，过期画面会在转 RGBA 前直接跳过；落后超过 300 毫秒时丢弃非参考帧；可跳转的输入（`File` / `Bytes`）落后超过 600 毫秒时会直接跳到当前已到时间的最新关键帧（绝不跳到未来的关键帧，保证声音不断、落后量大致不超过一组关键帧；`Feed` 与本地 MPEG-TS / MPEG-PS 走非参考帧丢弃加转换前跳过）。跳过的帧计入 `dropped_frames`，片尾最后一张画面始终保留。
- **数据不够时**，`status` 是 `Buffering`，攒够 150 毫秒（`buffer_high_ms`）就自己接着放。有声音时只看声音缓冲，避免慢解码把声音拖停；纯画面流（`Feed` / `Stream`）缺画面时仍会进入 `Buffering`。
- **跳转**：连着跳很多次，只做最后一次，所以拖进度条时每动一下都可以调 `seek`。准确的那张最后到。它解出来之前，文件和内存里的影片可能先给别的画面，每一张都比正在显示的更接近目标：一种是前一次跳转刚解好的；另一种是目标前面能单独解码的那一张，离目标超过 2 秒才给，拖动的时候超过四分之一秒就给。
- **放完时**，`status` 是 `Ended`，最后一张画面留着。这时再调 `play` 会从头放。
- **没有声卡**，或者声卡被拔掉，片子按原来的速度不出声地接着放，`no_audio_device` 为真。
- **片子坏了**，`status` 是 `Failed`，`error` 说明坏在什么时间。用 `seek` 可以跳过去接着放。
- `close` 会马上停住声音，再到单独的线程里放开声卡，因为 Mac 接着蓝牙耳机时，这一步可能要一两秒。

## 4K 和 HDR：画面留在显存里

一张 4K 画面转成 RGBA 有 33 MB；如果片子是 HDR，在 M4 的 Mac 上光转这一张就要 28 毫秒左右：每秒 60 张来不及，30 张也很勉强。在 macOS 上，画面可以留在显卡解码出来的地方，由你的程序交给系统的图层（`AVSampleBufferDisplayLayer`）。图层按片子原来的颜色显示，HDR 也一样。

打开片子时用 `ffmpeg_player::PlayerOptions::{ ..ffmpeg_player::player_options(), surfaces: true }`，然后：

```pion
/// Shows what belongs on the screen now: call it each time the window draws. `show` and `upload` are the program's own; the
/// first is a native function that gives a `CVPixelBufferRef` to the layer.
fn show_now(p : ffmpeg_player::Player) -> Unit {
  match p.picture_decoded() {
    Surface(s) => {
      let _ = s.with_pixel_buffer(fn(picture) { unsafe { show(picture.ptr(), s.rotation, s.mirrored) } })
      let _ = s.close() // always, or its memory is never given back
    }
    Rgba(f) => upload(f.rgba, f.width, f.height)
    Unchanged => () // go on showing the last one
    Empty => () // nothing to show yet
  }
}
```

用 [Invar](https://github.com/AFK-surf/invar) 写的窗口不用自己写 `show`：从它的提交 `4bd94909` 起，用 `layer=true` 建的 `ui::Stream` 有 `show_pixel_buffer(picture.ptr(), ts, turn=s.rotation, mirrored=s.mirrored)`，它把画面交给系统的图层，也替你转正；`ts` 是 `s.pts_us` 换成的毫秒。它返回 `false` 时画面没有显示，要换别的办法。窗口画第一帧时再调 `play`，不然片子的开头没人看见。

- **两种都要接得住。** 留不下来的画面会以 `Rgba` 给你，放到一半也可能换过来：显卡解不了的片子、`Feed` 里比声音早好几秒的一部分画面、`open_stream` 放的片子，以及 Linux 和 Windows 上的一切。`state` 里的 `on_surface` 告诉你上一张走的是哪条路。
- **要自己转正。** 显存里的画面是片子里存的样子，手机拍的往往是躺着存的：`mirrored` 为真就先左右翻转，再顺时针转 `rotation` 度。`Rgba` 已经是正的，也已经转成 SDR。
- **每张用完就 `close`。** 交出去以后就可以关，图层自己会留住正在显示的那张。攒到 64 张左右没关，片子就以 `Failed` 结束。
- `width`、`height` 和 `Hardware::Off` 不能和 `surfaces` 一起用，会返回 `BadArg`。

下面是在一台 M4 的 Mac mini 上量的：三个 3840 x 2160 的片子，各放十秒、放三遍，从读文件算到画面交到你的程序手里，没有窗口。处理器一栏以一个核为 100%：

| 片子 | 转成 RGBA | 留在显存里 |
| --- | --- | --- |
| HDR（HEVC），每秒 30 张 | 每秒显示 26 张，300 张里丢 30 到 39 张；处理器 91% | 30 张全显示；处理器 2% |
| SDR（H.264），每秒 60 张 | 60 张全显示；处理器 47% | 60 张全显示；处理器 3% |
| HDR（HEVC），每秒 60 张 | 每秒显示 26 张，600 张里丢 340 张左右；处理器 88% | 60 张全显示；处理器 2% |

在一台 M5 Pro 的 Mac 上，放进 1280 x 720 的窗口里：最后那个片子留在显存里，60 张全显示，整个程序占一个核的 17%；转成 RGBA，每秒只显示 32 张，占 120%。

`Surface` 还能做什么，比如截图，见 [`ffmpeg` 的说明](../ffmpeg/README.zh.md#画面留在显存里surfaces)。

## 内存

等着显示的画面默认能用 128 MiB（`max_video_queue_bytes`）。以 3840 × 2160 为例，可以放 4 张 RGBA 画面，留在显存里的按每像素 3 字节算，可以放 5 张。画面再大也允许放两张。下一张有多大按上一张估算，所以画面变大时可能超出上限。

文件和内存里的影片通常有两个读取器，一个读画面，一个读声音。`Feed` 以及带画面的本地 MPEG-TS / MPEG-PS 影片只有一个，这样几段时钟各自从零开始的录像首尾相接时也能对齐。画面排满了，它还可以往后读声音，路过的画面另存成压缩包，存满 32 MiB 就停（每包多算 1024 字节，最后一包可以超过上限）。声音通常存一秒，等画面时最多存十秒。设置的缓冲时间更长时，按设置的时间存。读过十秒画面还没读到声音时，[读取器](../ffmpeg/README.zh.md) 可以用静音补上空缺。

压缩包和解码后的画面都排满时，播放器可以提早结束缓冲。播放中，声卡里的声音也放完了，播放器才补静音，补到能显示下一张画面、腾出空间为止。后来读到的声音，已经放过的那段时间就跳过。下一段录像的时钟往回跳超过一秒时，播放器会放完上一段的画面和声音，再跟着新时钟走。每张画面、每段声音是第几段录像的，由[读取器](../ffmpeg/README.zh.md)告诉它，所以没有声音的那一段就是安静的，后面一段的声音会等到自己的画面。

HLS 和 DASH 流在往后读声音时，等着显示的画面仍可能超过上限。

这些数只算排队用的内存。解码器、输入数据、当前画面和程序自己留下的画面都另占内存。

## 哪些平台真机试过

| 系统 | 试过 | 没试过 |
| --- | --- | --- |
| Linux，x86-64 | [从这里开始](#从这里开始)的每一步，从空的 Debian 13 一直走到片子放完，没有声卡。CI 用假的声音设备跑这个包的测试 | 真声卡 |
| macOS，arm64 | 同样的步骤，用户目录是空的。一台真的 Mac（M5 Pro，macOS 27），用自带的扬声器放，FFmpeg 不是用 Homebrew 装的：从终端里运行，放了三遍，每遍 1253 张画面全都放了出来，最多比声音晚 7 毫秒。同一时刻由后台服务启动的那几遍，分别跳过了 33、41、13 张，因为程序只要求等 5 毫秒，系统却让它等了 40 多毫秒。GitHub 的 macOS 15 是虚拟机，程序全由服务启动，最多跳过 18 张。`surfaces` 用[上面](#4k-和-hdr画面留在显存里)那三个片子试过，有窗口和没有窗口都放了。HDR 片子停在同一张画面，和系统自带的播放器比，每个像素都一样 | 蓝牙耳机、能显示 HDR 的屏幕 |
| Windows，x86-64 | 同样的步骤，在 GitHub 的 Windows Server 2022 上：虚拟机，没有声卡，编译用的是 MSYS2 的 GCC 16。放了三遍，每遍 1253 张画面：两遍全都放了出来，一遍跳过 2 张，最多比声音晚 30 毫秒。像拖进度条那样连着调 180 次 `seek`，路上放出 112 到 116 张画面，停下来以后是准确的那一张 | 真声卡、Windows 10 和 11 |

测试里放了十分钟的片子，时间是数出来的，没有真等，声音和画面相差始终在 40 毫秒以内。测试还包括跳转、变速、声音中间有空缺、声音来得晚或结束得早、HLS，以及坏掉的片子。没试过：连放几个小时，以及真实服务器上的网络流。

## 行为变化

为旧版本写的程序可能会注意到的变化，以及该怎么办。

| 版本 | 以前 | 现在 | 要改什么 |
| --- | --- | --- | --- |
| 0.3.7 | 用 Pion 0.3.0 编不过：随 `ffmpeg_stream` 一起来的 `url` 和 `crypto` 还写着 `#verify` | 换成了去掉它的版本 | 不用改 |
| 0.3.5 | 本地文件或内存里的 MPEG-TS / MPEG-PS 影片（`Player::open`、`open_bytes`、`open_imm`）由几段时钟各自从零开始的录像首尾相接时，画面可能大量丢帧或卡住，后一段的声音也可能提前配着没声音那一段放出来 | 带画面的本地 MPEG-TS 和 MPEG-PS 改用单读取器一起读画面和声音，首尾相接的录像保持对齐，没声音的那一段保持安静，画面一张不少 | 不用改 |
| 0.3.4 | `Feed` 里几段录像首尾相接、其中一段没有声音时，下一段的声音会提前配着没声音那一段的画面放出来，轮到自己的画面时已经放完。某一段只有一两秒时，后面一段还可能少放几张画面 | 没声音的那一段就是安静的，每段声音都配着自己的画面，画面一张不少 | 不用改 |
| 0.3.3 | 用 `Feed` 放影片时，为了找下一段声音，可能把剩下的画面全解码了放在内存里 | 现在也按[内存上限](#内存)排队，另存一些压缩包。声音来得太晚时可能用静音代替。即使前一段声音还没放完，下一段录像也可以从零开始计时 | 不用改。上限只算等着显示的画面 |
| 0.3.0 | 拖进度条的时候，大多要等停下来才有画面：画面解好时如果程序又调了一次 `seek`，这张就扔掉。内存里的影片只给准确的那一张 | 文件和内存里的影片，路上就给画面，每一张都比正在显示的更接近目标，准确的那张最后到（[详情](#用在窗口里)）。上一次 `seek` 还没到的时候，再 `seek` 到同一个位置，什么也不会变 | 不用改。程序如果把 `seek` 之后的第一个 `New` 当成准确的那张，要改成看它的 `pts_us` |

## 许可证

本包是 MIT。它调用的 FFmpeg 有自己的许可证：见 `ffmpeg` 的[安装和许可证](../ffmpeg/README.zh.md#安装和许可证)。
