# ffmpeg_stream

[English](README.md) · [完整接口清单：每个类型和函数的签名与说明（英文）](API.md)

用 [`ffmpeg`](../ffmpeg/README.zh.md) 播放 HLS（RFC 8216）和 DASH（ISO/IEC 23009-1）。这两种格式都把视频切成很多小段（分片），再用一份清单列出它们的地址；HLS 的清单叫播放列表，DASH 的叫 manifest。这个包给出流里的画面和声音，可以跳到任意时间，也可以中途换清晰度。

**它不建立任何连接。** 它告诉你接下来需要哪个地址，由你的程序去取，或者拒绝。播放列表和 DASH 清单里的每个地址都是别人写的，所以程序能连到哪里，只由程序自己决定。

录播和[直播](#直播)都能放。`Stream::open` 接收哪一种的地址都行，下面的内容对 HLS 和 DASH 都适用；[DASH](#dash) 一节说明它有什么不同。不打算做的：`SAMPLE-AES` 和 DRM（版权加密）；遇到它们会以 `Unsupported` 失败，绝不会放出错误的内容。低延迟播放列表按普通直播播放，也就是没有低延迟的效果。

## 想做什么，用哪个

| 想做什么 | 用哪个 |
| --- | --- |
| 播放录播或直播 | `Stream::open`、`Stream::reader`、`StreamReader::read_frame` |
| 按它的要求去取数据，或者拒绝某个地址 | `Stream::next`、`give`、`done`；`refuse` |
| 有东西取不到时重试，或者跳过一段 | `Stream::fail` |
| 跳到某个时间，回到直播的最新位置 | `Stream::seek` |
| 看有哪些清晰度和声音，并切换 | `Stream::info`、`pick_quality`、`pick_sound` |
| 画面落后时跳过过时帧，不断声音 | `StreamReader::set_video_skip_before`、`take_skipped_video`、`set_video_discard` |
| 把流保存成文件，或者截图 | 把画面和声音交给 [`ffmpeg`](../ffmpeg/README.zh.md) 的 `Writer` 或 `encode_image`（会重新编码） |
| 自己生成 HLS 或 DASH | 不是这个包：用 [`ffmpeg`](../ffmpeg/README.zh.md) 的 `Writer::open` 写到本地文件夹 |

**还没有的**（标着「在做」的已经在写）：

- 用扬声器放出声音，在屏幕上显示画面（在做）。现在这个包给你的是解码后的画面和声音，怎么放由程序决定
- 读取流里的字幕

## 用法

两边同时工作：几个线程负责取数据，一个线程负责读。

先看取数据的一边。`next` 说接下来要哪个地址，`ask.range` 是只需要其中一段时的范围。每取到一块就调用 `give`：回答 `More` 就继续；`Wait` 表示存着的已经够多，等 `room` 说有空位再读；`Unwanted` 表示播放位置已经换到别处，可以断开了。取完调用 `done`，没取成就调用 `fail`：

```pion
fn serve(world : World, s : ffmpeg_stream::Stream) -> Unit {
  while let Some(ask) = s.next() {
    if !allowed(ask.url) {
      s.refuse(ask.id)
      continue
    }
    // `ask.range` is the part that is wanted, if not all of it. For each piece that comes:
    //   match s.give(ask.id, bytes) {
    //     More => ()
    //     Wait => if !s.room(ask.id) { break } // enough is waiting: read no more until there is room
    //     Unwanted => break                    // the reader went elsewhere: hang up
    //   }
    // Then `s.done(ask.id)`, or `s.fail(ask.id, what)` when it did not work.
    fetch(world, s, ask)
  }
}
```

再看读的一边。下面的 `play(s)` 由你来写：先调用 `s.reader()`，再反复调用 `read_frame`，直到它返回 `None`。最后的 `close` 无论如何都会让那些线程结束：

```pion
let s = ffmpeg_stream::Stream::open("https://example.com/film.m3u8", ffmpeg_stream::stream_options())?
scope(world, fn(sc : Scope) -> Unit {
  for _ in 0..<2 {
    spawn(sc, fn() -> Unit { serve(world, s) })
  }
  play(s) // `s.reader()`, then `read_frame` until it answers `None`
  s.close() // ends the threads, whatever happened
})
```

[`examples/play`](examples/play/src/main.pion) 用网页服务器完整地做了这些：`pionc run examples/play -- https://example.com/film.m3u8 10 60 out.jpg` 从第一分钟起解码 10 秒，并保存一张画面。

## 跳转

服务器让你跳转到新地址时，要在连接它**之前**检查，不能等收到回答之后再看：那时请求已经发出去了。所以请关掉 HTTP 库的自动跳转，每次跳转都这样做：

1. 用和第一个地址同样的规则检查新地址；
2. 域名只查一次，检查得到的 IP 地址，然后就连这个地址（再查一次可能得到另一个）；
3. 调用 `moved(ask.id, url)`。播放列表里的地址常常只写了后半截，没写服务器，之后就会接着新地址去找。

`examples/play` 就是按这个顺序做的；如果地址来自别人，请照搬它的做法。

## 有东西取不到时

默认什么都不会跳过：先给出前面的内容，然后失败。用 `Stream::fail` 说明该怎么办：

| | |
| --- | --- |
| `Retry(ms)` | 过这么多毫秒后再要一次，换一个新的 `id`。`Ask.tries` 说明已经失败了几次。读的一方照样只等 `timeout_ms`：答应再试一次，不等于有了进展 |
| `Skip` | 跳过这个分片。后面的内容时间不变，所以中间会有空缺，`Stream::skipped` 说明从什么时候开始、有多长。对播放列表、密钥或初始化数据来说，它等于 `Stop` |
| `Stop` | 读的一方以 `Failed` 失败 |

如果在 `timeout_ms` 内没有来任何能让播放前进的东西，就以 `TimedOut` 失败。这些不算前进：失败的尝试，或者没有比上一次取得更多的尝试；没有新内容的直播播放列表；画面卡住时声音还在继续，或者反过来。所以，想撑过一分钟的断网，就把 `timeout_ms` 设得比一分钟长，期间一直回答 `Retry`。断网期间，最后大约三张画面还留在 FFmpeg 里排序，要等后面的数据来了才给得出来。

## 跳转时间、清晰度、尺寸

- `seek` 可以在任何线程上调用。不再有用的请求就此作废：`give` 回答 `Unwanted`，`wanted` 返回 `false`，迟到的数据不起作用。播放列表里写的时间可能和分片自己的差几毫秒，所以正好落在两个分片之间的时间，可能得到第二个分片的第一张画面。
- `pick_quality` 从第一个还没取到的分片开始切换，没有空缺也没有重复。`StreamReader::quality` 说明上一张画面是哪种清晰度。不会自动切换：网速有多快，程序自己知道。
- **切换后画面的尺寸会变**，变成新清晰度的尺寸。每个 `VideoFrame` 都有自己的 `width` 和 `height`。想要尺寸始终不变，就在 `StreamOptions.read` 里把两个都设好，所有清晰度都会缩放到这个尺寸。
- 声音保持开始时的采样率和声道数，不管后面的分片是什么。
- `EXT-X-DISCONTINUITY`（HLS 里的断点标记，例如中间插播广告）：时钟、编码和尺寸都可能在这里改变。`read_frame` 给出的时间照样连续，不会跳。

## 直播

- `StreamInfo.is_live` 说明后面还会有内容。这时每到该更新的时候，`next` 就会再要一次播放列表，读的一方什么都不做时也一样，所以取数据的线程要一直工作。
- 从离结尾多远的地方开始，由播放列表规定；没写就是三个分片。`from_us` 和 `duration_us` 是目前能取到的最早和最晚的时间：两个都会增长，要重新调用 `info` 才看得到。
- **时间**从第一次取到的播放列表里的第一个分片算起，不是从直播开始算。它跟着分片内部的时钟走，所以即使播放列表里的时长是四舍五入的，放几天也不会偏。已经播放过的内容，时间不会再变。时间不会小于 0；如果播放列表写的时长差得很多，等听到第一个分片真正的时间之后，`from_us` 会移到那里。
- `seek` 可以跳到这个范围里的任何位置。更早的时间等于现有最早的位置，更晚的时间等于这个流开始播放时会选的位置：`seek(9223372036854775807L)` 就是回到最新。
- **落后太多时**（比如暂停了很久），从服务器还保留着的第一个分片继续。`skipped` 说明空缺从什么时候开始、有多长。
- 服务器说这是最后一个分片时，`is_live` 变成 `false`，读完之后返回 `None`。如果服务器在 `timeout_ms` 内没有列出任何新内容，就当作它已经不在了：`TimedOut`。分片长度的三倍如果比 `timeout_ms` 更长，就按三倍算。

## DASH

DASH 的清单（`.mpd`）以 `AskKind::Playlist` 的形式要，其他不是分片的东西也一样：文件的索引，以及当前时间。

| 怎么列出分片 | |
| --- | --- |
| `SegmentTemplate` | 用编号或时间拼出地址；所有分片一样长，或者用 `SegmentTimeline` 写明每段多长 |
| `SegmentList` | 一个接一个地写出地址，或者写出同一个文件里的各段范围 |
| `SegmentBase` | 一个带索引（`sidx`）的文件，会先按范围把索引要来 |
| 都没有 | 一个文件就是一个分片 |

- **时段**（Period，DASH 把影片分成的几大段）一个接一个，时间不会跳，不管各自的时钟、编码或尺寸是什么。分片如果在时段开始之前就开始，或者在它结束之后才结束，会在边界处剪掉。`StreamInfo` 列出的是版本最多的那个时段里的版本；在其他时段里，播放最接近的版本。
- **声音**几乎总是单独放在自己的分片里，所以至少用两个线程取数据。清单标为主要的那条声音排在第一个。
- **直播**的清单往往只取一次，之后靠当前时间推算现在有哪些分片。如果清单写明了怎么向服务器问时间（`UTCTiming` 的 `direct`、`http-iso`、`http-xsdate`），`ffmpeg_stream` 就用服务器的时间，否则用本机的时钟。如果时间差了好几秒，就会过早去要分片，或者开始的位置太靠后。从服务器拿不到时间时，只能用本机的时钟。
- 会返回 `Unsupported` 的：只提供 DRM 内容；清单的一部分放在别处（`xlink`）；只有 WebM 分片；指向索引的索引。快进用的画面，以及播放器看不懂就不能播放的版本（`EssentialProperty`），不会出现在可选列表里。低延迟流按完整的分片播放，所以没有低延迟的效果。事件和字幕不会读。

## 限制

| `StreamOptions` | 默认 | 最多 | |
| --- | ---: | ---: | --- |
| `ahead` | 3 | 16 | 提前要多少个分片；画面和单独的声音各算各的 |
| `max_asks` | 2 | 8 | 同时在取的请求数 |
| `max_segment_bytes` | 64 MiB | 256 MiB | 更大的分片以 `TooLarge` 失败 |
| `max_waiting_bytes` | 128 MiB | 1 GiB | 已经给了、还没播放的量；超过后 `give` 回答 `Wait` |
| `timeout_ms` | 30000 | | 直播时至少是分片长度的三倍 |

`give` 回答 `Wait` 之后还继续给，不会被拦住，直到这个分片超过 `max_segment_bytes`。播放马上要用的那个分片总是放行，否则会永远等下去。

## 能读什么

- HLS：MPEG-TS、分段 MP4（`EXT-X-MAP`）、ADTS 和 MP3 的分片，可以是整个文件，也可以是文件里的一段范围；单独播放列表里的声音（`EXT-X-MEDIA`）；变量（`EXT-X-DEFINE`）；`EXT-X-GAP`。
- DASH：分段 MP4 和 MPEG-TS 的分片，按[上面](#dash)的方式找到。
- `AES-128` 加密。密钥和其他东西一样要（`AskKind::Key`）。解密在 Pion 里进行，在一台忙碌的服务器上，单核每秒约 40 MB：远远超过播放影片所需，但在手机上也不是没有代价。
- 字幕不会读。

用的是 `ffmpeg` 包自带的 FFmpeg，也可以用系统里的（5.1 或更高版本）：怎么选、怎么随程序分发，见[那边的说明](../ffmpeg/README.zh.md#安装和许可证)。浏览器里不能用。

测试用了 FFmpeg 生成的分片、RFC 8216 和 ISO/IEC 23009-1 里的例子、故意弄坏的分片，还手工试过公开的录播和直播流。DASH 方面，用七份清单（FFmpeg 写出的每种分片列法各一份）比较过画面和声音，和 `ffmpeg` 命令行从中解码的结果逐字节相同。
