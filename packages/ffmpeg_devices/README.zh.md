# ffmpeg_devices

[English](README.md) · [完整接口清单：每个类型和函数的签名与说明（英文）](API.md)

在 Linux、Windows 和 macOS 上录摄像头、麦克风和屏幕。录到以后的事，交给 [`ffmpeg`](../ffmpeg/README.zh.md)。

- **看有什么**：列出摄像头、麦克风和屏幕，带着人能看懂的名字。
- **管权限**：查程序有没有权限用；在 macOS 上，还能让系统弹窗去问人。
- **录**：录一个摄像头或屏幕，录一个麦克风，或者画面和声音一起录。录得再久，声音也不会和画面慢慢错开。
- **录到的随你用**：`open` 返回的就是普通的 `ffmpeg::Reader`，加滤镜、存成文件、推直播，都和处理视频文件一样。
- **丢了会告诉你**：程序太慢、设备漏给，少了多少画面和声音，都有计数。

**打算正式用之前先看这里：** 摄像头还一次都没试过，真的麦克风也没试过。哪个系统上试过什么，见[哪些平台真机试过](#哪些平台真机试过)。

## 想做什么，用哪个

| 想做什么 | 用哪个 |
| --- | --- |
| 让用户挑一个设备 | `list` |
| 查程序有没有权限用 | `access` |
| 让 macOS 弹窗去问人 | `ask_access` |
| 录屏幕、摄像头、麦克风，或者画面和声音一起录 | `open`，再用 `Reader::read_frame`，完整的程序见[从这里开始](#从这里开始) |
| 只录屏幕的一部分，或者不录鼠标指针 | `DeviceOptions` 的 `x`、`y`、`width`、`height` 和 `cursor` |
| 指定画面的尺寸和帧率、声音的采样率和声道数 | `DeviceOptions` |
| 摄像头比声音慢，把两边对齐 | `DeviceOptions.audio_delay_ms` |
| 存成文件，或者推直播 | `ffmpeg::Writer::open`、`ffmpeg::Writer::open_url`，两样都有的程序见 [`examples/record`](examples/record/src/main.pion) |
| 结束录制，一点也不丢 | `Reader::end_capture`，再一直读到 `None` |
| 查有没有丢画面、丢声音 | `Reader::capture_stats` |
| 录电脑正在放的声音 | Linux：麦克风列表里叫 monitor 的那个。其他系统：[`audio_loopback`](../audio_loopback)（英文），见[下面](#录电脑正在放的声音) |

**还没有的**：

- Wayland 的屏幕：返回 `Unsupported`，绝不会给你黑屏
- iOS、Android 和浏览器
- 在 Windows 上快速录屏：见[有多快](#有多快)
- 在 Linux 和 Windows 上，不能用 `ffmpeg` 包自带的 FFmpeg，那里面没有 `libavdevice`，要用系统里的（见[第 3 步](#从这里开始)）。macOS 不需要它，所以可以用自带的

## 从这里开始

1. 先装好 [Pion](https://github.com/AFK-surf/pion)，在 Linux 和 Windows 上还要装 FFmpeg 的库。Debian、Ubuntu：`apt install libavdevice-dev libavfilter-dev libavformat-dev libavcodec-dev libswscale-dev libswresample-dev`。Windows：MSYS2 的 `mingw-w64-ucrt-x86_64-ffmpeg`，或者别的带 `avdevice` 的版本。macOS：不用再装别的。怎么装、怎么随程序自带一份，详见[安装和许可证](../ffmpeg/README.zh.md#安装和许可证)。

2. 建一个项目，加上这两个包。它们不在默认的包索引里，所以要写明从哪里取：

   ```sh
   pionc init app
   cd app
   pionc add ffmpeg --registry https://github.com/AFK-surf/pion-native.git
   pionc add ffmpeg_devices --registry https://github.com/AFK-surf/pion-native.git
   ```

3. 把下面这段加到 `pion.toml` 末尾。开头两行允许它们编译自带的 C 代码，不加的话，每次构建都会以 `E_EXTERNAL_NATIVE_DENIED` 结束。后面几行让 Linux 和 Windows 用系统里的 FFmpeg，不加的话，在这两个系统上链接不过：

   ```toml
   [native]
   allow_deps = ["ffmpeg", "ffmpeg_devices"]

   [link.dep.ffmpeg.linux]
   prebuilt = "none"

   [link.dep.ffmpeg.windows]
   prebuilt = "none"
   ```

4. 把下面的程序放进 `src/main.pion`。它把屏幕和麦克风录 10 秒，存成 `screen.mp4`：

   ```pion
   import "ffmpeg"
   import "ffmpeg_devices"

   /// The one the system prefers, else the first.
   fn preferred(kind : ffmpeg_devices::Kind) -> Result[Option[String], ffmpeg::FfmpegError] {
     let mut id : Option[String] = None
     for d in ffmpeg_devices::list(kind)? {
       if id.is_none() || d.is_default {
         id = Some(d.id)
       }
     }
     Ok(id)
   }

   /// Records the screen and the microphone.
   fn record(path : String, seconds : Int) -> Result[Unit, ffmpeg::FfmpegError] {
     let screen = preferred(ffmpeg_devices::Kind::Screen)?
     let microphone = preferred(ffmpeg_devices::Kind::Microphone)?
     let r = ffmpeg_devices::open(ffmpeg_devices::device_options(0, 0, 30), video=screen, audio=microphone)?
     let mut video : Option[ffmpeg::VideoConfig] = None
     let sound : Array[ffmpeg::AudioConfig] = []
     for s in r.info()?.streams {
       if s.kind == ffmpeg::StreamKind::Video {
         video = Some(ffmpeg::video_config(s.width, s.height, 30))
       } else {
         sound.push(ffmpeg::audio_config(s.sample_rate, s.channels))
       }
     }
     let w = ffmpeg::Writer::open(path, ffmpeg::WriterConfig::{ ..ffmpeg::writer_config(), video, audio: sound })?
     let mut is_ending = false
     while true {
       match r.read_frame()? {
         Some(Video(v)) => {
           let _ = w.write_video_at(v.rgba, v.pts_us)? // with its time, since a device may leave a picture out
           if v.pts_us >= seconds.to_int64() * 1000000L && !is_ending {
             is_ending = true
             r.end_capture()? // what was taken until now still comes, then `None`
           }
         }
         Some(Audio(a)) => w.write_audio(a.pcm)?
         None => break
       }
     }
     r.close()?
     w.finish()?
     w.close()
   }

   /// `None` once the program may use such devices, else why it may not. Under macOS the person is asked first.
   fn why_not(world : World, kind : ffmpeg_devices::Kind) -> Option[String] {
     let before = ffmpeg_devices::access(kind)
     // Of the screen macOS does not tell whether anybody was asked yet: it says `Denied` then, too.
     if before == ffmpeg_devices::Access::NotAsked || before == ffmpeg_devices::Access::Denied && kind == ffmpeg_devices::Kind::Screen {
       match ffmpeg_devices::ask_access(kind) {
         Ok(_) => ()
         Err(e) => return Some(e.message())
       }
     }
     for _ in 0..<300 {
       match ffmpeg_devices::access(kind) {
         Allowed => return None
         NotAsked => sleep_ms(world, 200) // the question is on the screen: a minute to answer it
         Denied => return Some(ffmpeg::FfmpegError::Other(ffmpeg::NO_ACCESS).message()) // says where to change it
         Unsupported => return Some(ffmpeg::FfmpegError::Other(ffmpeg::NO_CAPTURE).message())
       }
     }
     Some("nobody answered the question of macOS")
   }

   pub fn main(world : World) -> Int {
     for kind in [ffmpeg_devices::Kind::Screen, ffmpeg_devices::Kind::Microphone] {
       if let Some(why) = why_not(world, kind) {
         io_eprintln(world, why)
         return 1
       }
     }
     match record("screen.mp4", 10) {
       Ok(_) => 0
       Err(e) => {
         io_eprintln(world, e.message())
         1
       }
     }
   }
   ```

5. 运行：

   ```sh
   pionc run .
   ```

   在 macOS 上，第一次运行时，系统会问能不能让你用的那个终端录屏幕，程序说一声没有权限就结束了。允许以后，重开终端，再运行一次：屏幕的权限要重新启动才生效。这一次系统会问麦克风，允许了就开始录。

要推直播，把 `Writer::open` 换成 `Writer::open_url`，其余不变。[`examples/record`](examples/record/src/main.pion) 两样都会，还能按名字选设备；录到一半设备没了，已经录到的也会保留。

## 靠什么读设备

| 系统 | 摄像头 | 麦克风 | 屏幕 |
| --- | --- | --- | --- |
| Linux | V4L2 | PulseAudio；PipeWire 兼容 PulseAudio；两个都没有时用 ALSA | X11 |
| Windows | DirectShow | DirectShow | GDI |
| macOS | AVFoundation | AVFoundation | AVFoundation |

在 Linux 和 Windows 上，读设备的是 FFmpeg 的 `libavdevice` 库；在 macOS 上，这个包自己用系统的 AVFoundation 读。单独做成一个包，是为了让只处理文件的程序不必链接这些。

macOS 上录屏用的是 `AVCaptureScreenInput`，不是更新的 ScreenCaptureKit：到 macOS 26 为止，SDK 都没有把它标为弃用，而且屏幕上没有变化时，它也照样给画面。

## 选设备

- `list` 列出某一类现在有哪些设备。给人看 `name`，把 `id` 交给 `open`。`id` 不适合存起来以后再用：Linux 上摄像头的编号，换个插法就会变。
- 一次 `open` 可以给一个摄像头或屏幕、一个麦克风，或者各一个。还要更多，就开几个 `Reader`：`CaptureStats.started_mono_us` 说明每个 `Reader` 的第 0 秒是什么时刻，用的是整台机器共用的一个时钟。
- 摄像头给不出你要的尺寸或帧率，就报错 `DEVICE_MODE`，绝不会换一个给你。填 0 表示由它自己选，选了什么看 `Reader::info`。
- macOS 上，麦克风最多给两个声道，要更多就报错 `DEVICE_MODE`。
- 屏幕的颜色都是 sRGB。macOS 给出的是视频用的颜色，所以在那里会换算回来；测试机器上，每个数最多差 1，接近全黑时最多差 2。
- `width`、`height`、`x`、`y` 用来只录屏幕的一部分。`width` 和 `height` 填 0 就是整个屏幕；宽或高是单数时，会少最后一列或最后一行，因为 H.264 和大多数编码只收双数。

## 权限

`access` 只是查，不弹窗，也不问人。`open` 会先做同样的检查，所以摄像头或麦克风被关掉时，马上就报错，不会录出黑屏或者没有声音的文件。

[上面](#从这里开始)那个程序里的 `why_not` 把下面这些都做了：先查；没问过就让 macOS 去问，等人回答；不行就说出原因。

| 系统 | `Denied` 是什么意思 |
| --- | --- |
| Linux | 当前用户打不开 `/dev/video*`：一般要加入 `video` 组 |
| Windows | 在「设置 → 隐私和安全性」里，摄像头或麦克风对整台机器或者对桌面程序关掉了 |
| macOS | 有人选了不允许；如果是屏幕，也可能是还没问过。在「系统设置 → 隐私与安全性」里改 |

用 X11 的 Linux 和 Windows，程序读屏幕都不需要谁同意，所以那里的 `access` 总是 `Allowed`。

macOS 会问坐在电脑前的人，每一类设备问一次：

- `NotAsked` 就是还没问过。`ask_access` 会让系统弹窗去问，自己马上返回；答了什么，过后再看 `access`。`open` 从来不会弹窗：在得到同意之前，它报错 `NO_ACCESS`。
- **应用必须说明用途**，写在 `Info.plist` 里：`NSCameraUsageDescription` 和 `NSMicrophoneUsageDescription`。没有写，`ask_access` 就报错 `NO_PURPOSE`，因为不写就去问的应用，macOS 可能会直接让它退出。
- **屏幕**没有 `NotAsked`，因为 macOS 不说有没有问过。所以看到 `Denied` 时，调一次 `ask_access`。得到同意以后，程序要重新启动才能读屏幕。
- 在终端里启动的程序没有自己的权限：系统问的是终端，同意的也是终端。

## 声音和画面对齐

每个设备都有自己的时钟，声卡的时钟会比电脑的快一点或慢一点。录上十分钟，差距就可能大到能看出来。所以这里把所有时间换算到同一个时钟上，并且一直对声音做微小的拉长或压短：声卡的时钟差多少就调多少，这个数边录边学（最多 0.2%）；要追回已经有的差距时，再多调最多 0.07%。这些都听不出来。一次缺了 25 毫秒或更多的声音，大约半秒之内就会补上静音；多出来的会剪掉。这样后面的就不会错位。

用「同时闪一下、响一声」来量，量的是录好的 MP4，或者 `read_frame` 给出的内容：

| | 声音和画面差多少 |
| --- | --- |
| Linux 上录三次，每次十分钟，屏幕每秒 30 张，声音来自 PulseAudio | 第一分钟平均 5.0、5.4、-10.6 毫秒，最后一分钟平均 4.6、5.0、-12.6 毫秒。同一次录制里基本不变；差多少，要看闪的那一下落在两张画面之间的什么位置。单次来看，机器空闲时 601 次里有 2 次比平均多差一张画面（33 毫秒）；机器很忙时 1194 次里有 30 次比平均多差 10 毫秒以上，最多 75 毫秒 |
| 在 GitHub 的虚拟机上录三次，每次 40 秒，macOS 15 和 26，屏幕每秒 30 张，声音来自 BlackHole（一个把播放的声音原样送回来的声音设备） | 声音平均比画面早：macOS 15 上 9 毫秒，macOS 26 上 15 和 20 毫秒。那里单张画面最多会晚 0.2 秒 |
| 用假设备模拟十分钟：声卡快或慢 0.02%，时间有 10 毫秒的跳动，系统时间被改了一小时 | 最多 20 毫秒；音高最多偏 0.09% |
| 同上，但声卡快或慢 0.1% | 最多 37 毫秒，出现在开头几分钟；在学会声卡的快慢之前，音高最多偏 0.17% |
| 中途缺了 45 到 150 毫秒的声音，或者同一段给了两次 | 一秒以后最多 20 毫秒 |

- **摄像头**从感光到交出画面要一些时间，常见的是 30 到 100 毫秒，而且它不说是多少。`audio_delay_ms` 可以让声音晚这么多。每种摄像头量一次就行，拍一下手就能量。
- **屏幕**每秒只看固定的次数，所以画面上的变化，平均要晚半张才被看到。这里把时间往前挪了这半张：单张画面前后最多差半张，每秒 30 张时是 17 毫秒，每秒 15 张时是 33 毫秒。
- **PulseAudio、ALSA 和 DirectShow** 在第一秒里说不准声音是什么时候的，最多会差 0.2 秒。这一秒会先留着，等时间准了，再带着正确的时间交给你。所以 `read_frame` 大约晚一秒才给出第一段声音，但一点也不会丢。

## 丢了东西怎么知道

每个设备有一个线程一直在读，读到的先放进队列，所以程序停顿一下，什么也不会丢。如果一直太慢，就先丢最早的画面。`Reader::capture_stats` 会计数：

| | |
| --- | --- |
| `dropped_frames`、`dropped_samples` | 程序太慢，队列满了。准确；声音按设备的采样率计 |
| `damaged_frames` | 设备自己说这张画面坏了。准确 |
| `missing_frames` | 按帧率本该来、却没有来的画面。这是估计：摄像头在暗处自己少拍几张，也会算进去 |
| `missing_samples` | 一直没有来的声音，补成了静音，按 `Reader` 的采样率计。一次不到 25 毫秒的，不补静音就能追回来，不计入 |
| `surplus_samples` | 麦克风给的声音比实际过去的时间还多，多出来的剪掉了 |

队列最多存半秒画面和 5 秒声音，并且各自不超过 256 MB。1920x1080、每秒 60 张的画面，正好是半秒（每张 8.3 MB）；3840x2160、每秒 30 张，是四分之一秒（每张 33 MB）。实测 2 秒没有人读：1920x1080 时队列占 261 MB，3840x2160 时占 284 MB，包括正在拷贝的一两张。

## 结束，以及设备中途没了

- **`end_capture`** 用来结束录制。之后 `read_frame` 会继续给出到这一刻为止录到的内容，声音和画面到同一个时间为止，然后是 `None`。请一直读到 `None`：声音比画面来得晚，马上停下就会丢掉最后一点声音。在测试机器上，Linux 需要 7 到 31 毫秒，macOS 需要 17 到 132 毫秒。录麦克风时，如果刚开始第一秒就结束，最多要一秒。
- **`close`** 会扔掉还没读的内容。在哪个线程调都行，正在等的 `read_frame` 会马上结束。它返回时，设备已经放开，可以再次打开。
- **设备被拔掉**，或者声音服务、屏幕没了：`read_frame` 会先给出到那时为止的内容，另一个设备的也一样，然后报错 `DEVICE_GONE`。是哪个设备，看 `CaptureStats` 的 `video_error` 和 `audio_error`。这时照常对 `Writer` 调 `finish`，文件到那里为止是完整的。
- **摄像头或麦克风一直没有数据**，满 5 秒（`silent_ms`）就报错 `DEVICE_SILENT`。它卡死在驱动里、另一个设备还正常时，也一样。是哪个设备，看 `video_error` 和 `audio_error`。
- 有一个例外：声音服务卡死。FFmpeg 卡在那里面时叫不回来，所以 `close` 最多等 5 秒，设备要到声音服务有回应时才放开。

## 录电脑正在放的声音

Linux 上，麦克风的列表里也有「monitor」，就是正送往扬声器的声音。像麦克风一样打开它就行。

其他系统上，[`audio_loopback`](../audio_loopback)（英文）能录电脑正在放的声音，但它给的声音不带时间，所以这个包没法让它和画面保持对齐：程序可以把它写成单独一条声音，但从哪里开始要自己算，而且录久了两边会慢慢错开。

## 有多快

Windows 的 GDI 很慢。GitHub 的测试机器没有显卡，跑了几次，最多是：

| 尺寸 | 每秒画面 |
| --- | ---: |
| 1920x1080 | 25 到 34 |
| 1280x720 | 39 到 45 |
| 640x360 | 47 到 52 |

`ffmpeg` 命令也一样：其中两次是 30 和 34，和这个包相同。**所以在 Windows 上录 1920x1080，不要指望每秒 60 张**；少了多少张，看 `missing_frames`。更快的办法（`ddagrab`，在显卡上做）计划以后加。

## 哪些平台真机试过

| 系统 | 屏幕 | 麦克风 | 摄像头 |
| --- | --- | --- | --- |
| macOS | 真的 Mac（M5 Max）上试过；GitHub 的虚拟机上也试过，macOS 15 和 26 | 只在 GitHub 的虚拟机上试过，用 BlackHole 代替麦克风 | 没试过 |
| Windows | 只在 GitHub 的虚拟机上试过 | 没试过 | 没试过 |
| Linux | 只试过虚拟的屏幕（`Xvfb`） | 只试过 PulseAudio 的虚拟声卡 | 没试过 |

- **真的 Mac，手工测的：** M5 Max，macOS 27，屏幕 1920x1080，每秒 30 张，录 10 秒。302 张一张没丢，每张最多晚 8 毫秒，用了一个 CPU 核的 12%。这次没有录声音，也没有写文件。
- macOS，在 CI 里：屏幕上不断换画面，再检查麦克风给出的声音和经过的时间一样长；那里的麦克风什么也听不到。在 GitHub 的虚拟机上手工测过：声音和画面对齐（[见上面](#声音和画面对齐)），以及屏幕 40 秒没有变化，它照样每秒给 30 张。
- Windows，在 CI 里：屏幕。
- Linux，在 CI 里：`Xvfb` 的屏幕上不断换画面，PulseAudio 里放提示音，再到 `read_frame` 给出的内容里去找这两样。手工测过：录制当中关掉屏幕、关掉声音服务、卸掉虚拟声卡。
- 所有系统：用假设备模拟时钟不准、中途停止、卡死、来得晚、画面损坏。

**还没试过的**，因为手边没有这样的机器：

- 任何摄像头（V4L2、DirectShow、AVFoundation）
- 任何系统上的真麦克风；Windows 上连虚拟的也没试过
- ALSA 和 PipeWire
- Linux 上真的显示器
- Mac 上的 Retina 屏、转了方向的屏、接了不止一台、4K，以及真机上每秒 60 张
- 名字里带冒号或中文的设备
- macOS 询问权限的弹窗，还没有人真的点过
