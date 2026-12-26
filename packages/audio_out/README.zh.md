# audio_out

[English](README.md) · [完整接口清单：每个类型和函数的签名与说明（英文）](API.md)

播放声音，并且告诉你现在正听到哪里，这样画面就能和声音对上。不需要任何界面框架。声音是 PCM，也就是没有压缩的采样，比如 [`ffmpeg`](../ffmpeg/README.zh.md) 解码出来的。

- **播放**：1 到 8 个声道，8 到 192 kHz，16 位整数或 32 位浮点数，从系统正在用的设备放出来。
- **时钟**：此刻听到的是第几帧，或者下一张画面出现时会听到第几帧。绝不会倒退。
- **控制**：暂停、跳转、调音量，等声音全部放完。
- **没有声音设备也不算出错**：没有设备，或者设备被拔掉，就按正常的速度不出声地接着放；设备回来了，声音自己回来。

**打算正式用之前先看这里：** 没有在真的 Windows 电脑上试过，也没有在 Linux 的真声卡上试过。哪个系统上试过什么，见[哪些平台真机试过](#哪些平台真机试过)。

## 想做什么，用哪个

| 想做什么 | 用哪个 |
| --- | --- |
| 播放声音 | `AudioOut::open`，再用 `write_f32_bytes` 或 `write_i16_bytes` |
| 等声音全部放完 | `drain`，再 `close` |
| 找出该配哪张画面 | `clock`，再用 `position_at` |
| 暂停、继续 | `pause` |
| 跳到别处 | `flush`，再从新位置开始写 |
| 调音量 | `set_volume` |
| 告诉用户没有声音设备 | 看 `clock` 里的 `no_device` |
| 没有声卡也能测试 | `AudioOut::open_fake`，再用 `fake_advance` |

| 系统 | 通过什么播放 |
| --- | --- |
| macOS | Core Audio 的默认输出 |
| Windows | WASAPI，共享模式 |
| Linux | PulseAudio；PipeWire 兼容 PulseAudio，也能用；两个都没有时用 ALSA。它们都在运行时才加载，编译时什么也不用装 |
| iOS、Android | 不支持，返回 `Unsupported` |

**还没有的**：

- iOS 和 Android
- 指定用哪个设备：系统用哪个就用哪个，系统换了，它也跟着换
- 变速播放：要由播放器自己把声音拉长或压短

## 从这里开始

1. 先装好 [Pion](https://github.com/AFK-surf/pion)。建一个项目，加上这个包。它不在默认的包索引里，所以要写明从哪里取：

   ```sh
   pionc init app
   cd app
   pionc add audio_out --registry https://github.com/AFK-surf/pion-native.git
   ```

2. 允许它编译自带的 C 代码：把下面这段加到 `pion.toml` 末尾。不加的话，每次构建都会以 `E_EXTERNAL_NATIVE_DENIED` 结束。

   ```toml
   [native]
   allow_deps = ["audio_out"]
   ```

3. 把下面的程序放进 `src/main.pion`。它播放半秒 440 Hz 的声音：

   ```pion
   import "audio_out"

   /// Half a second of 440 Hz.
   fn play_tone(ao : audio_out::AudioOut) -> Result[Unit, audio_out::AudioOutError] {
     let samples : Array[Double] = []
     for i in 0..<24000 {
       let s = (i.to_double() * 2.0 * 3.141592653589793 * 440.0 / 48000.0).sin() * 0.2
       samples.push(s) // left
       samples.push(s) // right
     }
     let pcm = audio_out::f32_bytes(samples)
     let mut at = 0
     while at < pcm.length() {
       // Takes what there is room for, and waits up to 50 ms for some.
       let frames = ao.write_f32_bytes(pcm.slice(at, pcm.length()), timeout_ms=50)?
       at = at + frames * 8 // two channels of 4 bytes
     }
     let _ = ao.drain(5000)? // `close` stops at once, so first wait until all of it was heard
     Ok(())
   }

   fn play() -> Result[Unit, audio_out::AudioOutError] {
     let ao = audio_out::AudioOut::open(audio_out::default_options())? // 48 kHz, stereo, 40 ms buffer
     let played = play_tone(ao)
     ao.close()?
     played
   }

   pub fn main(world : World) -> Int {
     match play() {
       Ok(_) => 0
       Err(e) => {
         io_eprintln(world, "no sound: \{e.message()}")
         1
       }
     }
   }
   ```

4. 运行：`pionc run .`

## 让画面跟上声音

每次画画面之前问一下 `clock`。它按你问的那一刻来算，不会等任何人。`position_frames` 是现在正听到的那一帧；想知道别的时刻，比如下一次刷新屏幕时会听到哪一帧，用 `position_at`：

```pion
/// The frame of the sound that is heard when the next picture appears.
fn frame_at(ao : audio_out::AudioOut, next_refresh_us : Int64) -> Result[Int64, audio_out::AudioOutError] {
  let c = ao.clock()?
  Ok(c.position_at(next_refresh_us)) // a time on the clock of `audio_out::mono_us()`
}
```

- 帧从 0 开始，按写入的顺序编号。`position_frames` 绝不会倒退。声音换到一个延迟更大的设备上时也一样：它会停下来等声音赶上。
- `advancing` 为真时，`position_at(t)` 等于 `position_frames + (t - at_mono_us) * sample_rate / 1000000`，但不会超过 `limit_frames`（再往后的还没写入，或还没确定会接着播），也不会早于 `start_frames`（现在这段声音开始的地方）。
- `advancing` 为假，说明现在没有声音：暂停了、断了，或者放完了。这时不管问哪个时刻，`position_at` 都等于 `position_frames`。
- 电脑睡眠后醒来，位置从原来的地方接着走，最多往前多走一个缓冲。
- 变速播放要由播放器自己换算：这里数的是你写进来的帧。

要跳到别处，比如用户拖了进度条：

```pion
/// Goes on elsewhere. Gives the number of the first new frame.
fn seek(ao : audio_out::AudioOut, pcm : Bytes) -> Result[Int64, audio_out::AudioOutError] {
  ao.flush()?
  let first = ao.clock()?.written_frames // while no other thread writes
  let _ = ao.write_f32_bytes(pcm)?
  Ok(first)
}
```

`flush` 之后，编号接着往下数，不会从 0 重来。旧的声音还会响大约一个缓冲那么久，这段时间里 `position_frames` 一直小于第一个新帧的编号。

## 写入声音

- 一帧就是每个声道各一个采样，交错排列，小端序。可以是 -1.0 到 1.0 的 `f32`，也可以是 `i16`，两种可以混着写。
- 每次写入，有多少空位就收多少，并告诉你收了几帧。队列能放下设备的四个缓冲，至少 200 毫秒。
- `pause`、`flush` 和 `set_volume` 只管得到还没交给设备的声音，所以要过大约一个缓冲才听得出来。`buffer_ms` 填 40，跳转后最快出声；填 200 或更多，电脑忙的时候更不容易断。
- `drain` 会等到已经写入的全部放完。`close` 是马上停。
- 在 macOS 上，蓝牙耳机启动可能要一两秒，`close` 会等它。怕卡住界面，就放到单独的线程里关。

| 声道数 | 顺序 |
| --- | --- |
| 1 | 单声道 |
| 2 | 左、右 |
| 3 | 左、右、中 |
| 4 | 左、右、左后、右后 |
| 5 | 左、右、中、左后、右后 |
| 6 | 左、右、中、低音、左后、右后 |
| 7 | 左、右、中、低音、正后、左侧、右侧 |
| 8 | 左、右、中、低音、左后、右后、左侧、右侧 |

ALSA 没有规定 7 个声道怎么排，所以在那里原样送出。

## 没有声音设备时

没有设备、设备被拔掉、声音服务退出或者没有反应时，会换成一个不出声的设备，按真实的速度继续收下你写的声音。大约每秒再问一次系统，设备回来了，声音就自己回来。这期间 `clock` 的含义不变，播放器不用为此另写代码。

- 设备没了的时候，它手里还没放完的声音（大约一个缓冲）可能就听不到了。
- `open` 大约半秒之内就会返回。系统要是更慢，就在后台接着等。
- `device_changes` 数的是换设备的次数，设备没了又回来也算。`underruns` 数的是声音接不上的次数，最后放完也算一次。

## 出错是什么意思

| | 什么意思 |
| --- | --- |
| `InvalidArg` | 参数不对：不支持的采样率或声道数，或者写入的数据不是整数帧 |
| `Closed` | 这个调用还在等，别的线程调了 `close` |
| `BadHandle` | 已经关掉了 |
| `Unsupported` | 在 iOS 或 Android 上 |
| `NoMem` | 系统没有内存可给 |
| `TableFull` | 同时打开的太多了。用完要关，不会自己关 |
| `Internal` | 系统拒绝了一件本来不该拒绝的事 |
| `Other` | 这个版本不认识的错误编号 |

没有声音设备不算出错，见上一节。

## 有多准

CI 的机器没有声卡。下面是手工测的：把声音服务实际放出来的声音录下来，一帧一帧和时钟比。

| 通过什么播放 | 时钟和声音差多少 |
| --- | --- |
| PulseAudio 17，缓冲 40、200、2000 毫秒 | 电脑很忙时 8 毫秒以内，大多不到 1 毫秒 |
| 同上，程序自己停住 0.1 到 1 秒 | 20 毫秒以内 |
| 同上，缓冲 40 毫秒，连放 10 分钟 | 21 毫秒以内，断声的地方除外，见下面 |
| ALSA 的 `pulse` 插件 | 大多在 4 毫秒以内。十次里有两次，插件报的延迟慢慢跑偏，最多 27 毫秒；还有一次短暂差了 31 毫秒 |
| Wine 里的 WASAPI | 电脑空闲时 16 毫秒以内，很忙时最多比声音慢 130 毫秒 |

- **断声旁边，最多快 30 毫秒。** 电脑太忙，声音服务自己会停住一下，声音就断了。它恢复之前，谁也没法知道断过。这段时间时钟会接着走，最多走到服务手里的声音放完为止。缓冲 40 毫秒时，最多比声音快 30 毫秒，另有一次慢了 41 毫秒：两次 10 分钟，一共 517790 个读数，有 256 个差了 20 毫秒以上。误差不会越积越多：连停 100 次以后，和停一次一样准。测的这个声音服务没有接声卡，所以电脑一停，声音也跟着停。

## 哪些平台真机试过

| 系统 | 试过 | 没试过 |
| --- | --- | --- |
| macOS | 通过 Core Audio 放过。核对的是 Core Audio 自己报的时间，没有录空气里的声音 | 蓝牙耳机 |
| Windows | 只在 Wine 里试过（Wine 能在 Linux 上运行 Windows 程序），结果见上面的表。CI 里跑过 C 的测试，没有声卡 | 真的 Windows 电脑 |
| Linux | PulseAudio 和 ALSA 的 `pulse` 插件，结果见上面的表；那台机器没有声卡 | 真声卡，ALSA 直接用声卡，蓝牙耳机 |
| Linux，用 PipeWire | 能放 | 时钟有多准：那里录音的时间本身就不准，没法用来测 |

CI 的机器都没有声卡，跑的是 C 的测试，以及在假设备上跑这一页的例子。在 Linux 的声音服务上手工测过：暂停、跳转、换默认设备、设备没了，以及声音服务退出、重启、卡死。
