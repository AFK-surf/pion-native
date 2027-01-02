# ffmpeg

[English](README.md) · [完整接口清单：每个类型和函数的签名与说明（英文）](API.md)

在 Pion 里处理音视频文件：看信息、转码、剪切拼接、加滤镜和字幕、截图、做动图。底下就是 FFmpeg，已经带好了：在 Linux、macOS 和 Windows 上，你和用你程序的人都不用装它。

- **解码**：得到 RGBA 画面（每个通道 8 位或 16 位）和 PCM 声音（没有压缩的采样，16 位整数或 32 位浮点数），能准确跳到任意一张画面。
- **滤镜**：画面和声音都可以经过 FFmpeg 的滤镜。
- **编码**：写成新文件，或者写进内存。
- **不重新编码**：换封装格式、剪切、拼接，速度和复制文件差不多，画质不变。「封装格式」指 MP4、MKV 这类外壳，里面装着压缩好的画面、声音和字幕，每一路叫一条「流」。

**剪视频之前先看这里：** 不重新编码时，视频只能从关键帧开始（关键帧是能单独解码的画面，别的画面要靠前后的画面才能还原）。所以剪出来的片段，会从你要的时间**之前**的那个关键帧开始：要 1.5 秒到 4.5 秒，得到的可能是 0 秒到 4.5 秒，长 4.5 秒；结尾之后也可能多留几张画面。`hide_before_start` 能让播放器从 1.5 秒开始放，但**前面那段只是藏起来了，还在文件里，谁都能取出来。要剪掉的是隐私内容，绝不能这样剪**：把要留下的那段重新编码（`transcode`，写上 `start_us` 和 `end_us`），前面的才真正没有了。

## 想做什么，用哪个

| 想做什么 | 用哪个 |
| --- | --- |
| 看文件里有什么：时长、尺寸、编码、有几条声音和字幕 | `probe` |
| 转码：换编码、尺寸或码率（会重新编码，通常会损失一些画质） | `transcode`；有几个输入和输出、要进度、要能取消时用 `Transcoder`。见[会用命令行的，照这张表写](#会用命令行的照这张表写) |
| 只重新编码画面或只重新编码声音，另一样原样保留 | `transcode`，不动的那一样编码器写 `"copy"` |
| 只换封装格式，不重新编码 | `remux` |
| 剪一段，或把几段接起来，不重新编码（只能从关键帧开始） | `remux`，每一段写一个 `Clip`；要显示进度或中途取消，用 `Remuxer` |
| 从准确的某一张画面剪起，前面的内容真正去掉 | `transcode`，写上 `start_us` 和 `end_us`，会重新编码 |
| 截图，存成 JPEG、PNG 或 WebP | `picture_at`，再用 `encode_image` |
| 做动图 | `transcode`，新文件名以 `.gif` 结尾；画面由你的程序画出来的：`Writer`，`format` 填 `gif` 或 `apng` |
| 只要声音 | 原样复制：`remux`，选 `Streams::Audio`；重新编码：`transcode`，写上 `map`；要采样数据：`Reader`，`ReadOptions` 里写 `video: false` |
| 换配乐，或加上另一种语言的声音 | `remux`，把那个声音文件写成一个 `Track` |
| 缩放、裁切、加水印、变速、混音，以及其他滤镜 | `transcode` 和 `Transcoder` 的 `filter`、`audio_filter`、`graph`；画面在你的程序手里时：`Filter` |
| 只解码一次，同时出几种尺寸和缩略图 | `Transcoder`，写几个 `Output`；画面要给你的程序时：`Filter` 的 `outputs` |
| 把声音调到统一的响度；找出静音、黑屏和镜头切换 | `Filter`，用 `note` 读出测到的结果 |
| 读写字幕文件 | `read_subtitles`、`write_subtitles` |
| 把字幕放进视频，观众可以开关 | 现成的视频：`remux` 加一个 `Track`；正在写的新文件：`SubtitlesConfig` |
| 把字幕或文字画在画面上 | `subtitles`、`drawtext` 滤镜，写进 `transcode` 或 `Filter`，并在 `pion.toml` 里加一行 [`prebuilt = "text"`](#带哪一份-ffmpeg)；[字幕用哪个字体](#字幕用哪个字体) |
| 处理过程中改音量、颜色或文字 | `Filter::command` |
| 把蓝光、DVD 的字幕（它们是图片）画到画面上 | `SubtitleReader`、`Filter::send_subtitle`，完整的程序见 [`examples/burn`](examples/burn/src/main.pion) |
| 把图片字幕一条一条读出来，得到图片和时间 | `SubtitleReader` |
| 读出美国电视节目的隐藏字幕（closed captions，藏在画面数据里） | `read_captions` |
| HDR：转成 SDR，或者保留 | 读：`ReadOptions.hdr`；写：`VideoConfig.transfer` 和 `VideoConfig.light` |
| 用硬件编码、解码 | `VideoConfig.encoder`（`h264_videotoolbox`、`h264_nvenc`）、`ReadOptions.hardware`、`Clip.hardware` / `transcode(..., hardware=Hardware::Auto)` |
| 解码出的画面留在显存里直接显示，不拷贝也不转换（macOS、iOS） | [`ReadOptions.surfaces` 和 `Reader::read_decoded`](#画面留在显存里surfaces) |
| 跳转的画面还没解出来就改去别处，或者先显示路上的一张：拖进度条用得着 | `Reader::read_step`、`Reader::read_passed` |
| 等着显示的画面已经排满了，还要接着读声音 | `Reader::read_sound`、`NextSound` |
| 几段录像首尾相接，要知道一张画面或一段声音是哪一段的 | `Reader::recording` |
| 让文件大小接近指定的数 | 两遍编码：先 `measure`，再 `transcode`；用 `Writer` 时是 `Writer::measure` |
| 放视频 | [`ffmpeg_player`](../ffmpeg_player/README.zh.md)；只把声音放出来：[`audio_out`](../audio_out/README.zh.md) |
| 把说的话转成文字或字幕 | [`whisper`](../whisper/README.zh.md) |
| 播放 HLS 和 DASH（把视频切成小段、通过网络播放的两种格式） | [`ffmpeg_stream`](../ffmpeg_stream/README.zh.md) |
| 把 HLS 或 DASH 写到本地文件夹 | `Writer::open`，`format` 填 `hls` 或 `dash`（会重新编码；`remux` 写不了） |
| 改标题、标签、章节和封面 | `remux` 的 `metadata`；新写文件用 `WriterConfig.metadata` |
| 读没有文件头的裸数据（YUV、PCM），或者把它原样装进封装格式 | [`raw_video`、`raw_audio`](#说明输入是什么inputraw_videoraw_audio)，填进 `ReadOptions`、`Clip` 或 `Track` 的 `input` |
| 把一串编了号的图片做成视频 | `Reader`，配 `input("image2", ..)`，再用 `Writer` |
| 改正视频里写错的颜色、像素形状等标记，不重新编码 | [`remux` 的 `bsf`](#复制时改数据包bsf) |
| 说明哪条声音或字幕是默认的、强制显示的、评论音轨等等 | `remux` 和 `WriterConfig` 的 [`dispositions`](#标记附件和时间码dispositionsattachments) |
| 指定流在容器里的四字母编码标签（`-tag` / `-vtag` / `-atag` / `-stag`） | `remux` 和 `WriterConfig` 的 [`codec_tags`](#标记附件和时间码dispositionsattachments)；`StreamInfo.codec_tag` |
| 把字幕要用的字体放进 Matroska 文件，或者取出来 | `remux` 和 `WriterConfig` 的 [`attachments`](#标记附件和时间码dispositionsattachments)；`read_attachment` |
| 从内存读，写进内存 | `Reader::open_imm`、`Reader::open_bytes`；`Writer::open_memory` |
| 一边编码一边拿到数据，例如直接送给网页 | [`Writer::open_outlet`](#一边编码一边拿到数据outletwriteropen_outlet) |
| 读网络摄像头或直播流，把直播推出去 | `Reader::open_url`、`Writer::open_url` |
| 录摄像头、麦克风或屏幕 | [`ffmpeg_devices`](../ffmpeg_devices/README.zh.md)（Linux、Windows、macOS） |
| 录下摄像头或直播，或者转给网页，不重新编码 | [`Remuxer::open_url`](#复制一个地址里的内容remuxeropen_url) |
| 一边换封装格式一边把影片发出去 | [`Remuxer::create_outlet`](#一边编码一边拿到数据outletwriteropen_outlet) |
| 读网上的文件 | 地址是你自己的：`Reader::open_url`；地址是别人给的：`Feed`，数据由你的程序去取 |
| 读别的不在本地文件里的内容 | `Feed`（知道总大小，可以跳着读）或 `Parts`（从头到尾依次到来）：数据由你的程序去取 |
| 查看每个数据包（可选原始字节和附加数据）和解码帧的信息 | [`PacketReader` 和 `FrameReader`](#数据包和帧) |

**还没有的**（标着「在做」的已经在写）：

- 在 Linux 和 Windows 上流畅地播放 4K 和 HDR（在做）：[`ffmpeg_player`](../ffmpeg_player/README.zh.md#4k-和-hdr画面留在显存里) 现在只有在 macOS 上放得顺
- 其他数据轨：相机记录的位置和传感器数据（GoPro 的 `gpmd`）、KLV。现在既不能读，也不会复制

## 从这里开始

1. 装好 [Pion](https://github.com/AFK-surf/pion)。大陆连 GitHub 常常超时，装 `pionc`、`pionc add` 和第一次编译都要连它，先设好 `https_proxy` 再开始；只有 FFmpeg 那个包下不来时，见[下载不下来的时候](#下载不下来的时候)。在 Linux、macOS 和 Windows 上不用装 FFmpeg：第一次编译时会自动下载（9～15 MB），把库放在你的程序旁边。想改用系统里的 FFmpeg、想要小一点的，或者给 iOS、Android 写程序，见[安装和许可证](#安装和许可证)。

2. 建一个项目，加上这个包。它不在默认的包索引里，所以要写明从哪里取：

   ```sh
   pionc init app
   cd app
   pionc add ffmpeg --registry https://github.com/AFK-surf/pion-native.git
   ```

3. 允许它编译自带的 C 代码：把下面这段加到 `pion.toml` 末尾。不加的话，每次构建都会以 `E_EXTERNAL_NATIVE_DENIED` 结束。

   ```toml
   [native]
   allow_deps = ["ffmpeg"]
   ```

4. 把下面的程序放进 `src/main.pion`。它把一个视频转成另一个，新文件名以什么结尾，就转成什么格式：

   ```pion
   import "ffmpeg"

   pub fn main(world : World) -> Int {
     let args = world_args(world)
     if args.length() != 3 {
       io_eprintln(world, "usage: app IN OUT")
       return 2
     }
     match ffmpeg::transcode(args[1], args[2]) {
       Ok(_) => 0
       Err(e) => {
         io_eprintln(world, "failed: " + e.message())
         1
       }
     }
   }
   ```

5. 运行：`pionc run . -- in.mov out.mp4`

   什么都不用设置：尺寸、帧率、色彩位数、HDR、声道、标签和章节都跟着原片，手机竖着拍的视频会转正。它做的就是 `ffmpeg -i in.mov out.mp4`，只是 H.264 换了一个编码器，[对画质和大小有什么影响](#没有-x264-时的-h264)。

## 会用命令行的，照这张表写

左边是 `ffmpeg` 命令，右边是这里的写法。用[系统里的 FFmpeg](#用系统里的-ffmpeg) 时，每一对得到的画面和声音逐字节相同（[怎么检查的](e2e/transcode/compare.sh)）。用自带的那份时，H.264 是例外：`ffmpeg` 命令多半用 x264 来编，而 x264 是 GPL 许可，自带的里面没有，所以同一行得到的影片看起来差不多，但[不是同一个文件](#没有-x264-时的-h264)。下面有三行要[换一份 FFmpeg](#带哪一份-ffmpeg)，在 `pion.toml` 里加一行就行：「把字幕画在画面上」用 `prebuilt = "text"`，写了 `libx264` 的两行用 `prebuilt = "gpl"`。

| 想做什么 | 命令行 | 用这个包 |
| --- | --- | --- |
| 换格式 | `ffmpeg -i in.mov out.mp4` | `ffmpeg::transcode("in.mov", "out.mp4")` |
| 缩小，并指定编码器和画质 | `ffmpeg -i in.mp4 -vf scale=-2:720 -c:v libx264 -crf 20 out.mp4` | `let video = ffmpeg::VideoConfig::{ ..ffmpeg::video_config(), encoder: "libx264", options: [("crf", "20")] }`<br>`ffmpeg::transcode("in.mp4", "out.mp4", filter="scale=-2:720", video=Some(video))` |
| 截一段，准确到某一张画面 | `ffmpeg -ss 1.5 -to 3 -i in.mp4 out.mp4` | `ffmpeg::transcode("in.mp4", "out.mp4", start_us=1500000L, end_us=Some(3000000L))` |
| 把两段接起来 | `ffmpeg -i a.mp4 -i b.mp4 -filter_complex "[0:v][0:a][1:v][1:a]concat=n=2:v=1:a=1" out.mp4` | `let clips = [ffmpeg::clip("a.mp4"), ffmpeg::clip("b.mp4")]`<br>`let graph = "[0:v][0:a][1:v][1:a]concat=n=2:v=1:a=1"`<br>`ffmpeg::Transcoder::open(clips, [ffmpeg::output("out.mp4")], graph=graph)?.run()` |
| 把字幕画在画面上 | `ffmpeg -i in.mp4 -vf subtitles=subs.srt out.mp4` | `ffmpeg::transcode("in.mp4", "out.mp4", filter="subtitles=subs.srt", files=["subs.srt"])` |
| 换声音 | `ffmpeg -i in.mp4 -i music.mp3 -map 0:v -map 1:a out.mp4` | `let clips = [ffmpeg::clip("in.mp4"), ffmpeg::clip("music.mp3")]`<br>`ffmpeg::Transcoder::open(clips, [ffmpeg::output("out.mp4", map=["0:v", "1:a"])])?.run()` |
| 做动图，每张画面各选最合适的 256 种颜色 | `ffmpeg -i in.mp4 -vf "fps=10,scale=320:-2,format=rgba,split[a][b];[a]palettegen=stats_mode=single[p];[b][p]paletteuse=new=1" out.gif` | `ffmpeg::transcode("in.mp4", "out.gif", filter="fps=10,scale=320:-2")` |
| 指定大小，编码两遍 | `ffmpeg -i in.mp4 -c:v libx264 -b:v 1M -pass 1 -an -f mp4 /dev/null`<br>`ffmpeg -i in.mp4 -c:v libx264 -b:v 1M -pass 2 out.mp4` | `let video = ffmpeg::VideoConfig::{ ..ffmpeg::video_config(), encoder: "libx264", bit_rate: 1000000L }`<br>`ffmpeg::measure("in.mp4", "stats.log", video)?`<br>`ffmpeg::transcode("in.mp4", "out.mp4", video=Some(ffmpeg::VideoConfig::{ ..video, measured: "stats.log" }))` |
| 一个文件出两种尺寸，只解码一次 | `ffmpeg -i in.mp4 -vf scale=-2:720 big.mp4 -vf scale=-2:360 small.mp4` | `let big = ffmpeg::output("big.mp4", filter="scale=-2:720")`<br>`let small = ffmpeg::output("small.mp4", filter="scale=-2:360")`<br>`ffmpeg::Transcoder::open([ffmpeg::clip("in.mp4")], [big, small])?.run()` |
| 只留声音 | `ffmpeg -i in.mp4 -vn out.m4a` | `ffmpeg::transcode("in.mp4", "out.m4a", map=["0:a"])` |
| 缩小画面，声音原样保留 | `ffmpeg -i in.mp4 -vf scale=-2:720 -c:a copy out.mp4` | `let same = ffmpeg::AudioConfig::{ ..ffmpeg::audio_config(), encoder: "copy" }`<br>`ffmpeg::transcode("in.mp4", "out.mp4", filter="scale=-2:720", audio=Some(same))` |
| 调匀响度，画面原样保留 | `ffmpeg -i in.mp4 -c:v copy -af loudnorm out.mp4` | `let kept = ffmpeg::VideoConfig::{ ..ffmpeg::video_config(), encoder: "copy" }`<br>`ffmpeg::transcode("in.mp4", "out.mp4", video=Some(kept), audio_filter="loudnorm")` |

右边的写法，以及后面的片段，都要放进一个返回 `Result[.., ffmpeg::FfmpegError]` 的函数里。

`ffmpeg`、`ffprobe`、`ffplay` 的每一个选项在这里怎么写，或者为什么没有：[OPTIONS.zh.md](OPTIONS.zh.md)。

`-filter_complex` 写在 `graph` 里，名字照旧：`[0:v]` 是第一个输入的画面，`[1:a:0]` 是第二个输入的第一条声音。`-map` 对应 `map`，`-vf` 对应 `filter`，`-af` 对应 `audio_filter`；编码器的选项写进 `VideoConfig.options` 和 `AudioConfig.options`，封装格式的选项写进 `WriterConfig.options`。滤镜要读的文件，必须列在 `files` 里。Windows 的完整路径里有冒号，写进滤镜时要经过 `filter_path`：`filter="subtitles=\{ffmpeg::filter_path(srt)}", files=[srt]`。

要显示进度、能中途取消，或者有几个输入和输出：

```pion
let small = ffmpeg::VideoConfig::{ ..ffmpeg::video_config(width=640), bit_rate: 800000L }
let outputs = [
  ffmpeg::output("full.mp4", map=["[v]", "0:a"]),
  ffmpeg::output("small.mp4", map=["0:v"], config=ffmpeg::WriterConfig::{ ..ffmpeg::writer_config(), video: Some(small) }),
]
let marked = "[0:v][1:v]overlay=x=W-w-32:y=32[v]"
let t = ffmpeg::Transcoder::open([ffmpeg::clip("in.mp4"), ffmpeg::clip("logo.png")], outputs, graph=marked)?
while true {
  let p = t.step()? // `t.close()`, on any thread, cancels it
  if p.done {
    break
  }
  io_println(world, "\{p.copied_us / 1000000L} of \{p.total_us / 1000000L} s")
}
t.close()?
```

画面从头到尾不经过你的程序，所以和命令行一样快。想看或者想改每个像素，见[自己处理每一张画面](#自己处理每一张画面)。

## 用法

依次是：看文件里有什么；取一张画面，宽 320 像素，方向和播放器里看到的一样；把它存成图片文件（JPEG、PNG 或 WebP；文件不到 1.5 秒就结束时没有画面）；让读出来的画面和声音直接变成写文件要的尺寸和采样率；自己指定编码器和它的选项。

```pion
// What is in it
let info = ffmpeg::probe("in.mp4")?

// One picture, 320 pixels wide, as players show it
let thumb = ffmpeg::picture_at("in.mp4", 1500000L, width=320, upright=true)?

// It as a file: JPEG, PNG or WebP
match thumb {
  Some(picture) => {
    let jpeg = ffmpeg::encode_image(picture, "jpeg", quality=85)?
  }
  None => () // the file ends before 1.5 s
}

// Pictures and sound of another size and rate, for a writer that is configured like that
let same = ffmpeg::ReadOptions::{ ..ffmpeg::read_options(), width: 1920, height: 1080, sample_rate: 48000, channels: 2 }
let r = ffmpeg::Reader::open("in.mp4", same)?

// An encoder of your choice, with its options
let video = ffmpeg::VideoConfig::{ ..ffmpeg::video_config(1920, 1080, 30), encoder: "libx264", options: [("crf", "20")] }
let w = ffmpeg::Writer::create("out.mp4", Some(video), Some(ffmpeg::audio_config(48000, 2)))?
```

做一个 GIF，结果是内存里的字节，不是文件。每张图各自选最合适的 256 种颜色；alpha（不透明度）低于一半的地方变成透明：

```pion
let config = ffmpeg::WriterConfig::{ ..ffmpeg::writer_config(), video: Some(ffmpeg::video_config(320, 180, 10)), format: "gif" }
let w = ffmpeg::Writer::open_memory(config)?
w.write_video(rgba)? // and the others
let gif = w.finish_bytes()?
w.close()?
```

`open_memory` 能写所有「只有一个文件」的格式，`mp4` 和 `webm` 也行，但不能和 `index_first` 一起用。要颜色完整的动图：用 `format: "apng"` 加 `pixel_format: "rgba"`；如果 FFmpeg 带有相应的编码器，也可以用 `format: "webp"` 加 `encoder: "libwebp_anim"` 和 `pixel_format: "bgra"`。JPEG 和 WebP 只认一种颜色换算矩阵 BT.601，所以不论多大都按它写。0.5.2 之前，高 720 像素及以上的图用的是 BT.709 的矩阵，显示出来颜色略有偏差；所以同一张图，现在得到的字节和以前不同。

几条声音轨，各自标明语言；再加上一个网页不用等全部下载完就能播放的 MP4。最后一段是按语言找出法语声音，不管它排在第几条：

```pion
let track = fn(language : String) -> ffmpeg::AudioConfig {
  ffmpeg::AudioConfig::{ ..ffmpeg::audio_config(48000, 2), tags: [("language", language)] }
}
let both = ffmpeg::Writer::open(
  "out.mp4",
  ffmpeg::WriterConfig::{ ..ffmpeg::writer_config(), video: Some(video), audio: [track("eng"), track("fra")], index_first: true },
)?
both.write_audio(english)?
both.write_audio(french, track=1)?

// The French sound of a file, whatever its place
let info = ffmpeg::probe("out.mp4")?
for s in info.streams {
  if s.kind == ffmpeg::StreamKind::Audio && s.tag("language") == Some("fra") {
    let r = ffmpeg::Reader::open("out.mp4", ffmpeg::ReadOptions::{ ..same, audio_streams: [s.index] })?
  }
}
```

`audio_streams` 里有好几条时，`read_from` 会同时给出这一帧，以及它属于哪条流。

标题、章节和封面。同一个 `Metadata`，新写文件时可以用（`WriterConfig.metadata`），复制时也可以用。下面还演示了怎么读出文件的标题和封面，以及只改标题、其余照旧：

```pion
let about = ffmpeg::Metadata::{
  tags: [("title", "A walk"), ("artist", "Somebody")],
  chapters: [
    ffmpeg::Chapter::{ start_us: 0L, end_us: 60000000L, title: "Uphill" },
    ffmpeg::Chapter::{ start_us: 60000000L, end_us: 90000000L, title: "The view" },
  ],
  cover: Some(jpeg), // the bytes of a JPEG or PNG file
}
ffmpeg::remux("walk.mp4", [ffmpeg::clip("out.mp4")], metadata=Some(about))?

// What a file says, and its cover as a picture file
let info = ffmpeg::probe("walk.mp4")?
let title = info.tag("title")
let picture = ffmpeg::cover("walk.mp4")?

// Another title, the rest as it was
let retitled = ffmpeg::Metadata::{ tags: [("title", "Our walk")], chapters: info.chapters, cover: picture }
ffmpeg::remux("ours.mp4", [ffmpeg::clip("walk.mp4")], metadata=Some(retitled))?
```

字幕，就是文字加上时间。下面依次是：读出来（`.srt`、`.vtt`、`.ass` 文件也行）；写成单独的文件（两种格式都有的样式会保留）；放进一个现成的 MP4，画面不重新编码；用 `Writer` 写进新文件：

```pion
let cues = ffmpeg::read_subtitles(ffmpeg::Source::File("in.mkv"))? // or a .srt, .vtt or .ass file
for c in cues {
  io_println(world, "\{c.start_us} \{c.end_us} \{c.text}")
}
ffmpeg::write_subtitles("words.vtt", cues)? // .srt, .ass; the styles that both know stay

// Into an MP4 that is there, without encoding the picture again
ffmpeg::write_subtitles("words.mp4", cues)?
let words = ffmpeg::Track::{ ..ffmpeg::track("words.mp4"), tags: [("language", "eng")] }
ffmpeg::remux("out.mp4", [ffmpeg::clip("in.mp4")], tracks=[words])?

// Into a new file with a `Writer`
let own = [ffmpeg::cue(0L, 2000000L, "Hello"), ffmpeg::cue(2500000L, 4000000L, "two\nlines")]
let config = ffmpeg::WriterConfig::{ ..ffmpeg::writer_config(), video: Some(video), subtitles: [ffmpeg::subtitles_config(own)] }
```

`Writer` 只收配置里写的那个尺寸的画面，以及那个采样率和声道数的声音。请像上面那样，让 `Reader` 直接给出同样的规格：采样率不一样，声音就会以错误的速度播放。不写 `upright` 时，画面按存储时的样子给出：手机拍的视频会是横躺的。

不重新编码，速度和复制文件差不多。下面依次是：

1. 换封装格式；只要声音。
2. 取 5.5 秒到 12.3 秒。实际从 5.5 秒之前的关键帧开始，位置在 `starts[0]`。
3. 让播放器从 5.5 秒开始放，适合网页。从那个关键帧到 5.5 秒之间的画面仍然在文件里，见下文。
4. 列出关键帧。
5. 把几段接起来，并显示进度；在 `done` 之前调用 `close` 就是取消。
6. 录像中途断了（程序崩溃、没电），把还能读的部分存成一个完整的文件；`cut` 表示后面丢了一段。

```pion
// Another container; only the sound
ffmpeg::remux("out.mp4", [ffmpeg::clip("in.mkv")])?
ffmpeg::remux("sound.m4a", [ffmpeg::clip("in.mp4")], streams=ffmpeg::Streams::Audio)?

// 5.5 s to 12.3 s, really from the keyframe before 5.5 s: `starts[0]`
let piece = ffmpeg::Clip::{ ..ffmpeg::clip("in.mp4"), start_us: 5500000L, end_us: Some(12300000L) }
let starts = ffmpeg::remux("piece.mp4", [piece])?
// Played from 5.5 s, for a web page. The pictures from the keyframe on stay in the file: see below
let exact = ffmpeg::Clip::{ ..piece, hide_before_start: true }
ffmpeg::remux("exact.mp4", [exact], index_first=true)?
let snap = ffmpeg::keyframes(ffmpeg::Source::File("in.mp4"), from_us=0L, to_us=Some(60000000L))?

// Several, with progress; `close` before `done` cancels
let m = ffmpeg::Remuxer::create("joined.mp4", [piece, ffmpeg::clip("in.mp4")])?
while true {
  let p = m.step()?
  if p.done {
    break
  }
}
m.close()?

// A recording that broke off (a crash, an empty battery): what can be read of it, in a whole file
let saved = ffmpeg::remux_keep_cut("saved.mp4", [ffmpeg::clip("broken.mkv")])?
let is_short = saved.cut // its end is missing
```

除了片段自己的流，还可以加进其他文件的流。下面先是用另一段音乐代替原来的声音，从第 2 秒开始；然后是再加一种语言和字幕：

```pion
// Other music in place of the sound, from 2 s on
let music = ffmpeg::Track::{ ..ffmpeg::track("music.m4a"), offset_us: 2000000L }
ffmpeg::remux("music.mp4", [ffmpeg::clip("in.mp4")], streams=ffmpeg::Streams::Video, tracks=[music])?

// Another language and subtitles as well
let german = ffmpeg::Track::{ ..ffmpeg::track("german.m4a"), tags: [("language", "ger")] }
let words = ffmpeg::Track::{ ..ffmpeg::track("words.srt"), tags: [("language", "eng")] }
ffmpeg::remux("both.mkv", [ffmpeg::clip("in.mp4")], tracks=[german, words])?
```

如果只想重新编码声音（调大音量、混音、换编码），画面原样复制：读文件时写 `video: false`，用 `Writer` 把声音写成单独的文件（AAC 用 `.m4a`），再像上面加音乐那样，和原来的画面合成一个文件。

`examples/cut` 把这些做成了一个程序：`pionc run examples/cut -- out.mp4 in.mp4@5.5-12.3 in.mp4@20-30`。

FFmpeg 也可以自己去连接，用来读摄像头，或者把直播推出去：

```pion
let camera = ffmpeg::Reader::open_url("rtsp://192.168.1.20/stream", ffmpeg::read_options())?

let video = ffmpeg::VideoConfig::{ ..ffmpeg::video_config(1280, 720, 30), encoder: "h264_nvenc", bit_rate: 4000000L }
let config = ffmpeg::WriterConfig::{ ..ffmpeg::writer_config(), video: Some(video), audio: [ffmpeg::audio_config(48000, 2)] }
let live = ffmpeg::Writer::open_url("rtmps://live.example.com/app/key", config)?
```

要录下摄像头，直接复制就行，不用解码。下面的 `is_recording` 由你来写；摄像头断线时，已经录到的也会留下：

```pion
let m = ffmpeg::Remuxer::open_url("rtsp://192.168.1.20/stream", ffmpeg::CopyTo::File("today.mp4"))?
while is_recording() { // yours
  match m.step() {
    Ok(p) if !p.done => ()
    _ => break // the camera is gone
  }
}
m.stop()? // what came by then becomes a whole film
while !m.step()?.done {
}
m.close()?
```

想录得小一点，或者换一种格式，就把第一行换成下面这行，其余照旧。只有一点不同：`step` 返回 `InvalidData` 只是说有一小段坏了，再调用就接着往下做：

```pion
let t = ffmpeg::Transcoder::open_url("rtsp://192.168.1.20/stream", [ffmpeg::output("today.mp4", filter="scale=-2:480")])?
```

`ffmpeg::network(..)` 用来设置：允许用哪些协议、最多等多久、协议自己的选项，以及一个能中途取消的 `Cancel`。该用哪种办法，看地址是谁给的：

| 地址从哪里来 | 用哪个 |
| --- | --- |
| 你自己的程序或它的设置：自己的摄像头、自己的直播服务器 | `Reader::open_url`、`Writer::open_url`、`Remuxer::open_url`、`Transcoder::open_url` |
| 别人：比如有人贴进来的链接 | 文件用 `Feed`，HLS 和 DASH 用 [`ffmpeg_stream`](../ffmpeg_stream/README.zh.md)：连接由你的程序来建立，所以能先检查要连的是谁 |

不在本地、又不该让 FFmpeg 自己去连的内容，通过 `Feed` 读：由一个线程去取 `Reader` 要的那几段字节。所以从电影中间取一张画面，只需要几百 KB，不用下载整部电影。下面的 `fetch` 由你来写，数据每来一段就调用一次 `feed.give(offset, bytes)`；最后的 `close` 无论如何都会让那个线程结束：

```pion
let feed = ffmpeg::Feed::new(size)? // bytes in all
scope(world, fn(s : Scope) -> Unit {
  spawn(s, fn() -> Unit {
    while true {
      match feed.next() {
        Some(range) => fetch(world, range, feed) // yours: calls `feed.give(offset, bytes)` as they come
        None => break
      }
    }
  })
  read(feed) // `ffmpeg::Reader::open_feed(feed, ffmpeg::read_options())`, then as any reader
  let _ = feed.close() // ends the thread, whatever happened
})
```

[`examples/remote`](examples/remote/src/main.pion) 是从网页服务器读取的完整例子。如果网址来自别人，请照搬它的连接方式：只允许 HTTPS；域名只查一次；确认查到的是公网地址，然后就连这个地址；每次跳转之后也一样。先检查域名、再按域名去连是不够的：第二次查询可能得到另一个地址。

读和写之间可以放一个 `Filter`。滤镜可以一个接一个，也可以分叉、汇合，连起来的整体叫一张「滤镜图」，用 FFmpeg 自己的写法描述。下面这张会缩放、加上标志，并把速度变成两倍。`Needs(i)` 表示第 `i` 路输入该送下一帧了；没有更多时，调用 `f.end(input=i)`：

```pion
let f = ffmpeg::Filter::open(
  "[in]scale=1280:-2[a];[a][logo]overlay=W-w-32:32,setpts=PTS/2,fps=30",
  [ffmpeg::video_input(1920, 1080, 30), ffmpeg::video_input(200, 80, 30, label="logo")],
)?
let size = f.output()? // width, height, frame rate: to configure the writer with
let _ = f.send(ffmpeg::Frame::Video(logo), input=1)?
f.end(input=1)?
while true {
  match f.receive()? {
    Out(frame) => use_it(frame)
    Needs(i) => { // input i: send its next frame, or `f.end(input=i)` when there is none
    }
    End => break
  }
}
f.close()?
```

一张滤镜图可以有好几路输出。这样电影只解码一次，只有不同的部分才各做各的。下面用一个 `Reader`，同时得到两种尺寸，以及每秒一张缩略图。`outputs` 里的顺序决定各路输出的编号；`OutputEnd(n)` 表示那一路没有更多了，其他的可能还有：

```pion
let f = ffmpeg::Filter::open(
  "[in]split=3[a][b][c];[a]scale=-2:1080[hd];[b]scale=-2:720[sd];[c]fps=1,scale=320:-2[thumbs]",
  [ffmpeg::video_input(v.width, v.height, v.fps_num, fps_den=v.fps_den)],
  outputs=["hd", "sd", "thumbs"], // their order gives the numbers below
)?
let small = f.output(index=1)? // to configure the second writer with
while true {
  match f.receive_any()? {
    Out(0, Video(p)) => { let _ = hd.write_video_at(p.rgba, p.pts_us)? }
    Out(1, Video(p)) => { let _ = sd.write_video_at(p.rgba, p.pts_us)? }
    Out(_, Video(p)) => save(ffmpeg::encode_image(p, "jpeg")?)
    Needs(i) => { // as above
    }
    End => break // all of them
    _ => () // `OutputEnd(n)`: that one has no more, the others may
  }
}
```

[`examples/outputs`](examples/outputs/src/main.pion) 是完整的程序，带声音。在一台 4 个 vCPU 的 x86_64 Linux 虚拟机上，用 FFmpeg 7.1.6，把一段 10 秒、1080p、每秒 25 帧的 MPEG-4 + AAC 视频，做成 1080p、720p 和十张 320×180 的 JPEG：在一张滤镜图里全做完，实际用时 21.4 秒，CPU 时间 26.2 秒（3 次的中位数）；分三次跑，是 36.1 秒和 45.2 秒。实际用时少 40.6%，CPU 时间少 42.0%。

有些滤镜是用来测量的，它们把结果写在经过的帧上。在 `receive` 或 `receive_any` 之后调用 `f.note(name)`，读的是最后出来的那一帧上的结果，不管它来自哪一路输出；`f.notes()` 给出全部。要把声音调到统一的响度（这里是 -16 LUFS，LUFS 是响度单位），需要走两遍，第一遍只测量。每一帧上写的是到那里为止的响度，所以以最后一个为准；第二遍里的限幅器（`alimiter`）负责压住过响的地方：

```pion
let meter = ffmpeg::Filter::open("ebur128=metadata=1", [ffmpeg::audio_input(48000, 2)])?
// Send all the sound, and behind each frame that comes out:
match meter.note("lavfi.r128.I")? { // LUFS up to there, so the last one counts
  Some(value) => loudness = value
  None => ()
}
// Then once more through this, into the writer; the limiter catches what gets too loud:
let even = ffmpeg::Filter::open(
  "volume='pow(10,(-16-(\{loudness}))/20)',alimiter=limit=0.89:level=false",
  [ffmpeg::audio_input(48000, 2)],
)?
```

| 找什么 | 滤镜 | 结果的名字 |
|---|---|---|
| 静音 | `silencedetect=noise=-50dB:d=0.5` | `lavfi.silence_start`、`lavfi.silence_end`（加上 `mono=true` 时，后面带 `.1`、`.2` 等） |
| 黑屏 | `blackdetect=d=0.2` | `lavfi.black_start`、`lavfi.black_end` |
| 镜头切换 | `scdet=threshold=10` | `lavfi.scd.time` |
| 黑边（[GPL 的那份](#带哪一份-ffmpeg)才有） | `cropdetect` | `lavfi.cropdetect.w`、`.h`、`.x`、`.y` |

这四种写的是秒数或像素数。如果静音或黑屏一直持续到结尾，就只有开始，没有结束。`volumedetect` 和 `loudnorm` 只写到 FFmpeg 的日志里，请改用 `astats=metadata=1` 和 `ebur128`。

颜色查找表（LUT，一种调色用的文件）和要画到画面上的字幕（要写 [`prebuilt = "text"`](#带哪一份-ffmpeg)）都是文件，所以必须在 `files` 里列出来：

```pion
let look = ffmpeg::Filter::open(
  "lut3d=\{ffmpeg::filter_path(cube)},subtitles=\{ffmpeg::filter_path(srt)}",
  [ffmpeg::video_input(1920, 1080, 30)],
  files=[cube, srt],
)?
```

路径里可能有 `:`、`=`、`'`、`,`、`[`、空格这类在滤镜语言里有特殊含义的字符，`filter_path` 会把它们处理好。相对路径也能写，`files` 里和滤镜图里都从打开滤镜时程序所在的文件夹算起。

[`examples/transcode`](examples/transcode/src/main.pion) 是带声音的完整流程：文件、解码、滤镜、编码、MP4。

### 字幕用哪个字体

`text` 和 `gpl` 这两份不带字体，用的是系统里装的。字幕要的字体没有、画不出来，或者缺字，就换一个有这些字的，所以中文不用指定字体：

| | 系统里有没有中文字体 |
| --- | --- |
| Windows、macOS | 有，直接就能画。只有 Windows Server Core 的容器里没有（那里只有 Lucida Console 这一种字体），要自己带 |
| Linux | 装了才有。Debian 和 Ubuntu 上装 `apt install fonts-noto-cjk`，英文、中文、日文、韩文都在里面；其他文字和带重音的字母大多在 `fonts-noto-core` 里。精简的容器里往往一个字体都没有 |

一个字体都找不到时，`transcode`、`Transcoder` 和 `Filter` 返回 `Other(ffmpeg::NO_FONT)`，`message()` 里写着该装什么，不会给你一个没有字幕的文件。

用一行 `transcode` 时，只要字幕里有一个字是哪个字体都没有的，也返回这个错误，`measure` 也一样：一排方框同样等于没有字幕。`message()` 里会写明是哪些字。汉字、假名、各国的字母都算「字」；表情和各种符号不算，缺了照旧出片。

- **指定字体**：在 `subtitles=…` 后面接着写 `:force_style='FontName=Noto Sans CJK SC'`。
- **汉字的写法**：Linux 上没设语言（`LANG`）时，Noto CJK 按日文的写法画汉字，有些字和简体不一样。像上面那样指定字体，或者设 `LANG=zh_CN.UTF-8`，就是简体的写法。
- **每台机器画出来都一样**：自己带字体。放进一个文件夹，接着写 `:fontsdir=/opt/app/fonts:force_style='FontName=…'`，文件夹也列进 `files`。

`Transcoder` 和 FFmpeg 一样，缺了字也照画，那里是方框，或者空着：想照样出片就用它。画完以后可以问缺了什么（表情和符号也会说），也可以问用了哪些字体：

```pion
let graph = "subtitles=\{ffmpeg::filter_path(srt)}"
let t = ffmpeg::Transcoder::open([ffmpeg::clip("in.mp4")], [ffmpeg::output("out.mp4", filter=graph)], files=[srt])?
while !t.step()?.done {
}
for m in t.missing_text()? {
  if m.what is Characters(text) {
    io_println(world, "no font has \{text}")
  }
}
for f in t.fonts()? {
  io_println(world, "\{f.asked} was drawn with \{f.used}")
}
t.close()?
```

用 `Filter` 自己处理每一张画面的，打开时写 `check_text=true`，最后一张出来之后问它的 `missing_text()`。

`drawtext` 只用你在里面写明的那个字体。那个字体缺字从来不报错，只有 `missing_text()` 会说。

### 自己处理每一张画面

给要看像素、改像素的程序用。它也是把一个视频转成另一个，但每张画面都先变成 RGBA 交给你，再变回去：处理器要多干活，编码器越快、片子越好解码，差得越多，颜色也会损失一点。实测一次：用 `libx264`，预设 `veryfast` 时处理器时间是 `ffmpeg` 命令的 1.15 倍，`ultrafast` 时是 1.34 倍（一段颗粒很重的 1920 x 1080 H.264，29 Mbit/s，尺寸不变；Linux，x86-64，FFmpeg 7.1，三次平均）。尺寸、帧率和码率都要程序自己说：

```pion
// Writes the pictures that the filter has ready.
fn write_ready(f : ffmpeg::Filter, w : ffmpeg::Writer) -> Result[Unit, ffmpeg::FfmpegError] {
  while true {
    match f.receive()? {
      Out(Video(v)) => {
        let _ = w.write_video_at(v.rgba, v.pts_us)?
      }
      Out(Audio(_)) => ()
      Needs(_) => break
      End => break
    }
  }
  Ok(())
}

fn each_picture(from : String, to : String) -> Result[Unit, ffmpeg::FfmpegError] {
  let r = ffmpeg::Reader::open(from, ffmpeg::ReadOptions::{ ..ffmpeg::read_options(), upright: true })?
  let info = r.info()?
  let v = match info.video {
    Some(i) => info.streams[i]
    None => panic("no video in " + from)
  }
  let even = ffmpeg::Filter::open(
    "scale=round(iw/2)*2:round(ih/2)*2", // most encoders want even sizes
    [ffmpeg::video_input(v.width, v.height, v.fps_num, fps_den=v.fps_den)],
  )?
  let size = even.output()?
  let video = ffmpeg::VideoConfig::{
    ..ffmpeg::video_config(size.width, size.height, size.fps_num),
    fps_den: size.fps_den,
    bit_rate: 4000000L,
  }
  let audio = match info.audio {
    Some(i) => Some(ffmpeg::audio_config(info.streams[i].sample_rate, info.streams[i].channels))
    None => None
  }
  let w = ffmpeg::Writer::create(to, Some(video), audio)?
  while true {
    match r.read_frame()? {
      Some(Video(f)) => {
        let _ = even.send(ffmpeg::Frame::Video(f))?
        write_ready(even, w)?
      }
      Some(Audio(f)) => w.write_audio(f.pcm)?
      None => break
    }
  }
  even.end()?
  write_ready(even, w)?
  w.finish()?
  w.close()?
  even.close()?
  r.close()
}
```

## 具体行为

- **错误，以及默认不打印**：出了什么问题都在错误里，`message()` 用一句话说明；FFmpeg 自己给了原因的，会接在错误种类后面，例如 `Invalid argument: crop: Invalid too big or non positive size for width '6400' or height '10'`。请在得到错误的那个线程上、下一次调用之前问。FFmpeg 自己默认不往 stderr 打印任何东西；查问题时用 `set_log_level(ffmpeg::LogLevel::Error)`，就能看到它说的全部错误。
  - 有两个编码器会绕过 FFmpeg 自己打印：`libx265` 加选项 `x265-params=log-level=none` 就安静了，`libsvtav1` 要在环境变量里设 `SVT_LOG=0`。
  - FFmpeg 整个进程只有一个日志回调函数。这个包第一次打开东西时会装上自己的，并把所有日志继续转给 FFmpeg 自带的那个；程序在那之前装过的会被换掉。FFmpeg 读取这个回调时不加锁，所以如果程序里还有别的代码在其他线程上用 FFmpeg，请先用这个包打开一次东西。程序在那之后装上的回调会保留，只是 `message()` 里就没有 FFmpeg 给的原因了。只有三种时候会换回这个包的：连接网络；用 `tee` 格式写；画 `subtitles`、`ass` 字幕（没有字体这件事，只有 libass 的日志会说）。
- **读（`Reader`）**：片子在硬盘上，用 `Reader::open`。在内存里、以后不改，用 `open_imm`：收 `ImmBytes` 或其中一段，不复制。在内存里、还可能改，用 `open_bytes`：收 `Bytes`，复制一份。三个都解码最合适的一条视频流和一条声音流；也可以只要其中一种，或者用 `video_stream` 和 `audio_streams` 指定（声音最多 32 条）。指定的流不存在时返回 `NoStream`。各帧按文件里存放的顺序给出，时间从文件开头算起。`seek` 可以跳到任意时间，不限于关键帧：下一张就是那个时刻正在显示的画面，声音也从那里开始，哪怕它在文件里比同一时刻的画面靠前（最多 10 秒；很多 WMV 就是这样）。
  - 在录制文件（MPEG-PS、MPEG-TS）、DVD 和一些旧 AVI 里，跳转可能落在 MP2 或 AC-3 的一帧中间。VOB 文件开头也可能只有半帧。FFmpeg 有时把残片认成好几个包。对每条音轨，`Reader` 和 `FrameReader` 最多跳过开头 64 个这样的包，从下一整帧接着读。旧 AVI 的声音仍可能晚一帧。如果解码器拒收和整帧一样长的包，或本该有声音却一直读不到，读取就会报错。`PacketReader` 原样给出数据包，残片也在其中。
  - `Bytes` 用 `take_imm()` 变成 `ImmBytes`。这时如果还有别的东西拿着这份 `Bytes`，就会复制一份；装着它的那个 `Result` 也算，所以请在 `match` 里直接取：`Ok(b) => Reader::open_imm(b.take_imm(), options)`。
- **画面**是 RGBA，按视频流自己写明的颜色矩阵和数值范围换算；没写的话，高 720 像素及以上按 BT.709，以下按 BT.601，灰度按全范围。HDR（PQ 和 HLG 两种）默认转成 SDR，适合 sRGB 屏幕：约 100 cd/m² 以内亮度不变，HDR 的白色（203 cd/m²）落在最大亮度的 90%，更亮的部分压进剩下的 10%，SDR 没有的颜色会变淡。峰值亮度用文件里写的，没写就按 1,000 cd/m²。
  - 在 `ReadOptions` 里写 `hdr: ffmpeg::Hdr::Keep`，得到的是原样存储的颜色，和 0.5.0 之前的所有版本一样，适合自己做转换的程序。`StreamInfo.hdr` 说明源文件是不是 HDR。
  - 读 Dolby Vision 时不使用它自己的附加数据，所以 profile 5（它不带给其他播放器看的画面）颜色是错的；HDR10+ 当作 HDR10 读。
  - 这个转换在解码之外还要花时间（1920 x 1080 的一张，单核约 6 到 13 毫秒；用 `Rgba16` 时 15 到 40 毫秒）。它在缩放之后进行，所以不需要大图时就要小一点的尺寸。
  - 不需要转换 HDR 时，3840 x 2160、每色 8 位的一张，连解码在内的处理器时间和 `ffmpeg -vf format=rgba` 差不多：由一个线程来转，在六台 Linux 机器上最多多 6 %。Windows 上这个大小的每张还要多花 4 到 11 毫秒，用在新内存上。
  - **大画面由几个线程一起转**：核有富余时，一张 `Rgba8` 画面由最多四个线程分着转。HDR 转成 SDR 的，约 100 万像素以上、4 核起；其他的，约 400 万像素以上、6 核起。只算程序能用的核，不看机器一共有几个。结果逐字节相同。在一台 18 核的 Mac 上读 3840 x 2160 的片子，HDR 的从每秒 38 张变成 109 张，其他的从 116 张变成 269 张，处理器时间多 16 % 和 19 %（还要旋转的，多 27 % 和 37 %）。不管同时读多少部片子，帮忙的线程最多三个：没有画面要转时它们睡着，最后一个会用到它们的 `Reader` 关掉时结束。几部片子同时读，就平分这些线程；有四部或更多时，每张画面都由来要它的那个线程自己转。在 `ReadOptions` 里写 `threads: 1`，解码和转换就都在读的那个线程上做。
  - `ReadOptions.upright`（以及 `picture_at` 的 `upright=true`）给出播放器里看到的样子：按录制时写明的方向旋转、镜像，并把像素变成正方形（把偏短的一边拉长；如果会超过上限，就缩短另一边）。这时 `Reader::info` 给出的也是处理后的尺寸，`rotation` 为 0。手机竖着拍的片子，花的处理器时间和同样会把它转正的 `ffmpeg` 命令差不多：在一台 Linux 机器上，3840 x 2160、每色 8 位的，连解码多 3 %；HDR 转成 SDR 的，少 41 %。用 `Rgba16` 会久一些，因为要先做出整张再旋转。照片的方向写在 EXIF 数据里，也会照办，但 `info` 事先不知道。它默认关闭：如果程序自己会按 `StreamInfo.rotation` 旋转，再打开就会转两次。旋转角度不是 90 度的倍数时，画面保持原样，`rotation` 会写明角度。
- **更细的颜色，以及输出 HDR**：`pixels: ffmpeg::Pixels::Rgba16` 表示每个通道 16 位（每个像素 8 字节）。`ReadOptions`、`VideoConfig`、`video_input` 和 `Filter::open` 里要各自设置，而且全程都要选它：如果一步是 8 位、下一步是 16 位，FFmpeg 的滤镜在转换时会有误差，最多相当于 8 位的一到两级。
  - 编码器能写 10 位时就会写 10 位。能播放 10 位 H.264 的播放器很少，所以用 H.264 时请写明 `pixel_format: "yuv420p"`。
  - 要写 HDR，用 `VideoConfig.transfer` 说明：用 `Hdr::Keep` 读出来，再用原来的 `StreamInfo.transfer` 写回去，HDR10 还是 HDR10，HLG 还是 HLG。它只是一个说明，不做任何转换：SDR 画面不会因此变成 HDR。编码器没有 10 位时会拒绝（`NO_DEPTH`）。
  - `StreamInfo.light` 说明影片有多亮（MaxCLL、MaxFALL）、是在什么样的屏幕上制作的，`VideoConfig.light` 写回同样的内容。请把它传下去，否则电视只能猜。这里不做任何测量：改过亮度，或者画面是程序自己生成的，请填自己的数值，或者填 `None`。
  - Matroska（MKV）、WebM、MP4 和 MOV 会保存它。MPEG-TS 和裸 HEVC 文件只在画面数据里带有它，所以要读出第一张之后，`StreamInfo.light` 才有值；写的时候，要 FFmpeg 7.1 或更高版本，并且编码器会写进画面里（`libx264`、`libx265`、`libsvtav1`）。
- **两遍编码**，用来得到指定大小的文件：`Writer::measure(stats, video)` 先收一遍全部画面，只把每处有多难编码写进文件 `stats`；再用同样的 `video` 加上 `measured: stats` 写出影片。必须写明编码器和 `bit_rate`。只编一遍要靠猜：在一次后半段更难编码的测试里，`mpeg4` 和 `mpeg2video` 的大小差了约 20%，两遍只差 3%。如果看重的是质量而不是大小，用 `crf` 编一遍效果一样好，时间只要一半。`libx264`、`libx265`、`libvpx`、`libvpx-vp9`、`libaom-av1`、`mpeg4`、`mpeg2video` 和 `mpeg1video` 可以这样做，其他的会拒绝（`NO_PASSES`），硬件编码器也不行。`libx264` 和 `libx265` 会在 `stats` 旁边再写一个文件，所以请单独用一个文件夹，用完删掉。
- **AV1**：写 `encoder: "libsvtav1"`，选项例如 `options: [("crf", "35"), ("preset", "8")]`。这个包带的几份 FFmpeg 里，除了 `slim` 都有这个编码器，多数系统自带的也有；没有的话，错误是 `NoCodec`，`message()` 会说该换哪一份。解码 AV1 则每一份都可以。都是 1080p、画质相同时，`preset` 8 的文件比 x264 `medium` 小：实拍小 22%，动画片小 36%，两段屏幕录制都不到它的一半。编码速度上，实拍和动画比它快，屏幕录制比它慢（[数字](bundled/README.md#av1)）；录屏别用 10。12 个线程编 1080p 约占 1 GB 内存，加上 `("svtav1-params", "lp=2")` 降到约 490 MB，速度剩不到一半。画面至少要有 4096 个像素（64 x 64，或者 128 x 32），再小就是 `BadArgument`；SVT-AV1 4 以前的版本要求宽和高都不小于 64。`svtav1-params` 里不要用 `resize-*` 和 `superres-*`：在某些尺寸下，编码器会卡死或崩溃（[详情](bundled/README.md#av1)）。
- **声音**默认是 16 位 PCM；写 `sample_format: ffmpeg::SampleFormat::F32` 就是 32 位浮点数。`ReadOptions`、`AudioConfig`、`audio_input` 和 `Filter::open` 里要各自设置，所以全程都要选它。这样，步骤之间超过最大音量的部分不会被削掉，24 位录音里很轻的部分也能保留。最后写成什么由编码器决定：`aac` 接收浮点数，`flac` 得到 24 位，WAV 要超过 16 位就得写明 `pcm_s24le` 或 `pcm_f32le`。
- **写（`Writer`）**：当前这份 FFmpeg 有的封装格式和编码器都能用（用 `has_encoder` 查）。不写编码器名字，就用这种封装格式常用的那个，具体是哪个要看这份 FFmpeg 是怎么构建的（MP4 里的 H.264 用[哪一个](#没有-x264-时的-h264)）。
  - `write_video` 紧接着上一张，往后放一帧。`write_video_at` 放在离指定时间最近的那一帧；设了 `VideoConfig.variable_rate`，就正好放在那个时间，适合录屏、幻灯片，以及帧率本来就会变的影片。这时每张画面一直显示到下一张为止，最后一张按帧率显示一帧；想让它停留更久，就再写一次。
  - MP4 和 MOV 里，一张画面最长约九小时（否则 `BadArg`）；如果画面的存放顺序和显示顺序不同（有 B 帧，也就是要参考后面画面的帧），连续几张加起来也不能那么长：这要等编码器交出数据时才发现，返回 `COPY_CONTAINER`，这个 `Writer` 也就不能再用了。GIF 一张最长显示 655 秒，一秒最多 100 张。
  - `Writer::open` 接收 `WriterConfig`：可以有几条声音轨（封装格式能放几条就放几条，FLV、WAV 等只能放一条）、每条流的标签、封装格式的选项和 `index_first`。`Writer::create` 是只有一条声音轨时的简短写法。
  - 编码器或选项被拒绝时，那个路径上原来的文件不受影响。封装格式自己拒绝的情况，要等原来的文件已经被替换之后才会发现。
- **写 WMV、WMA 或 ASF**（`asf`、`asf_stream`）时，封装选项里别写 `audio_preload`，或者把它设为 `0`。把声音写在时间更早的画面前面，可能让 FFmpeg 直接中止程序。`Writer`、`Remuxer` 和 `Transcoder` 会在动文件前报 `BadOption`。`Writer` 还会检查 `tee` 的各个输出和 `segment` 的分段。给单个输出写选项（`[...]` 或 `segment_format_options`）时，零要直接写成 `0`。
- **这份 FFmpeg 有什么**：`has_encoder`、`has_decoder`、`has_protocol`、`has_bsf` 按名字查；`demuxers()`、`muxers()`、`filters()`、`pixel_formats()`、`sample_formats()`、`channel_layouts()`、`dispositions()`、`colors()` 和 `hwaccels()` 列出当前链接的 FFmpeg 支持且本包允许的全部名字，按字母排序。
- **标签、章节和封面**：用 `probe` 和 `cover` 读，用 `Metadata` 写。封面是 JPEG 或 PNG，能放进 MP4、M4A、MP3、FLAC 和 Matroska；其他格式（包括 MOV）会拒绝（`COPY_CONTAINER`）。封装格式没有地方放的标签和章节会被丢掉：MP4 只保留它认识的名字（`title`、`artist`、`album`、`date`、`comment`、`genre` 等；加上选项 `movflags=+use_metadata_tags` 就什么名字都行），FLAC 和 MPEG-TS 不保存章节。章节也算进 MP4 的长度：如果章节的结尾晚于画面，文件会变长。
- **滤镜（`Filter`）**：用 FFmpeg 自己的[滤镜语言](https://ffmpeg.org/ffmpeg-filters.html)（英文）描述一张滤镜图，最多 64 路输入，每路是 RGBA 画面或 PCM 声音；输出是一路画面或声音，也可以在 `outputs` 里起名字，最多 64 路。时间进出都是微秒，所以 `setpts`、`atempo`、`fps` 和 `trim` 会照它们的意思改变时间。有哪些滤镜，要看[带的是哪一份](#带哪一份-ffmpeg)：`drawtext`、`subtitles` 和 `ass` 在 `text` 和 `gpl` 里，`eq`、`boxblur` 这些只在 `gpl` 里。用了没有的滤镜，错误是 `NoFilter`，`message()` 会说该写哪一行。
- **滤镜的多路输出**（`outputs`）：滤镜图里每个没接上的末端都要起名字，而且只起一次（否则 `BadGraph`）。名字的顺序就是 `output`、`receive`、`receive_any` 和 `close_output` 用的编号（编号不存在是 `BadArg`）。只写 `receive()` 就是第一路。`sample_format` 和 `pixels` 对所有输出都有效。
  - `receive_any` 先把任意一路已经出来的给你，然后才要新的输入，所以不会越积越多。`receive(output=n)` 只等那一路，其他几路这期间出来的会先存着，合计最多 256 MiB 的帧。超过就在处理下一张之前返回 `Other(OUTPUT_FULL)`，一张都不会丢：去取走其他几路的，或者调用 `close_output(n)`，然后继续。最后几帧可能稍微超出上限。这里只计算已经出来的帧；滤镜内部攒着的（`reverse`，或者另一路输入落后时的 `overlay`）没有人计算，只有一路输出时也是这样。
  - `close_output` 释放存着的帧，之后再来的也丢掉。它省的是内存，不省计算；例外是某一路输入只通向这个输出：那路输入就此结束，`send` 会返回 `false`。
  - 提前结束的输出（`trim`）只结束它自己。滤镜图里有东西出错时，已经出来的帧还能取走，之后每一路都返回同一个错误。
  - 滤镜图自己产生的画面（`movie`、`testsrc`），没有输入可以等。FFmpeg 为某一路找下一帧时，找到之前不会返回；这期间 `movie` 或 `testsrc` 送给另一路的画面，这个包既不计算也不阻止：`movie=a.mkv,split[x][y];[x]select=0[none]` 会把整部电影读进内存。所以请用 `Reader` 读文件，再像其他输入一样用 `send` 送进去；`testsrc`、`color` 之类要写明 `duration`，或者在后面接 `trim`。
- **字体里没有的字**（`Transcoder::missing_text`；`Filter` 要先写 `check_text=true`，再问它的 `missing_text`）：对 `subtitles` 和 `ass`，依据的是 libass 画字时报告的情况，所以只包括到目前为止的画面里出现过的行；顶替用的字体里有的字也算有。`drawtext` 自己什么都不说，所以是拿你询问时它的文字，去 `fontfile` 里查：不包括 `%{...}` 代表的内容；用 `expansion=strftime` 时，也不包括 `%Y` 之类。`timecode` 按十个数字全都用到来算。没写 `fontfile`（有些系统会自己找一个）、字体的字符表损坏，或者用了 `text_source`，回答都是 `Unknown`（无法判断）。
  - 画 `subtitles` 和 `ass` 时用的是这个包的日志回调（见上面第一条），程序换掉过也会重新装上。正在画的时候，别的线程又装了一个，就回答 `Unknown`，也不写字体名。
  - 写了 `check_text=true` 的 `Filter`，一个字体都没有时不报 `NO_FONT`，而是由 `missing_text` 回答 `Everything`（整行都不在画面里）。
- **哪个字体都没有的字**（`transcode`、`measure`）：轮到画第一个这样的字时返回 `NO_FONT`，依据和 `missing_text` 对 `subtitles`、`ass` 说的一样。表情、符号、箭头、标点，还有 Unicode 留给大家自己用的那些码位，都不算字。单独占一个字符的重音（`é` 写成 `e` 加 U+0301），libass 会和字母合成一个来画时也不算，自带的那几份就是这样；写了 `shaping=simple`，或者用的是系统里 9 以前的 FFmpeg 的 `subtitles`，重音会分开画，那就算。`missing_text` 会回答 `Unknown` 的时候，不报错。
- **用了哪些字体**（`Transcoder::fonts`、`Filter::fonts`）：`asked` 是字幕要的名字，SRT 没写就是 `Arial`；`used` 是画的时候用的那个，写的是它的 PostScript 名；`file` 是它的文件，字幕自带的、`fontsdir` 里的，还有 Windows 上的，都是空的。一个名字可能有几行：一行画英文，一行画它没有的中文。
- **字幕**：`read_subtitles` 给出纯文字；如果有样式，`styled` 里还有带 ASS 代码（斜体、颜色、位置）的同一段文字；写的时候会转成目标格式有的样式。这样读出来再写回去，会丢掉 ASS 脚本里的样式表、字体和注释，以及每行里除一个以外的其他字段：要保留它们，就直接复制那条流。
  - SubRip（`.srt`）和 WebVTT（`.vtt`）用空行表示一条字幕结束，所以写的时候会去掉文字里的空行（SubRip 里，只有空格的行也会去掉）。SubRip 没有办法写出字面上的 `<b>`：再读回来会变成粗体。
  - MP4 同一时间只显示一条：几条重叠时，会合成一条，包含所有文字。文件开始之前就出现的字幕，从文件开头算起；那时已经结束的不会给出。文件里只有字幕时，至少要有一条能显示出文字，否则不会产生文件（`COPY_EMPTY`）。
  - ASS 的时间精确到 10 毫秒，SubRip 和 WebVTT 精确到 1 毫秒。文字必须是 UTF-8（或者带字节顺序标记的 UTF-16），否则是 `InvalidData`。藏在画面数据里的隐藏字幕（closed captions）用 [`read_captions`](#隐藏字幕read_captions) 读。
- **ASS 脚本的颜色**：从 FFmpeg 8 开始，如果脚本的 `[Script Info]` 里没有 `YCbCr Matrix: None`，`subtitles` 和 `ass` 会按「有限范围」给文字上色，在 RGBA 画面上也一样：白色变成 235，黑色变成 16。解决办法是在滤镜前面加 `format=yuv444p,`，或者把那一行写进脚本。SRT 文件不受影响。
- **硬件编码**：`h264_videotoolbox`、`h264_mf` 之类和普通编码器一样接收画面。在 Windows 上，不写名字时会先试着打开一次 `h264_mf`，打不开就换成 `libopenh264`。在 Mac 上，芯片编不了的 H.264 会自动改用苹果的软件编码器，写了 `h264_videotoolbox` 也一样：宽或高超过 4096 时；机器没有编码芯片时（例如虚拟机）；芯片没有空位时，它同时只编大约 30 部片子，所有程序加在一起算。它慢一些，不认画质，只认码率。不想用它，就写 `options: [("allow_sw", "0")]`，这样的画面就会报错。HEVC 要写 `options: [("allow_sw", "1")]` 才会改用它，不写就是这个报错。只接收显存里画面的编码器（`h264_vaapi`），会由这个包把画面复制到系统默认的设备上；没有这样的设备时，`Writer::create` 失败。[NVIDIA 显卡](#nvidia-显卡)可用 `h264_nvenc` 和 `hevc_nvenc`，较新的卡还可用 `av1_nvenc`。VAAPI 编码还没有在真实设备上试过。
- **硬件解码**：在 `ReadOptions` 里写 `hardware: ffmpeg::Hardware::Auto`，如果有 VideoToolbox、VAAPI、Direct3D 11 或 CUDA 设备，而且 FFmpeg 能用它解这条流，就交给它，否则用 FFmpeg 自己的解码器；`Reader::uses_hardware` 说明是不是芯片或显卡在解：用 FFmpeg 自己的解码器时是 `false`；Mac 上没有芯片能解 HEVC 时（例如在虚拟机里），VideoToolbox 会改用苹果的软件来解，这时也是 `false`。
  - 少数 H.264 和 HEVC 影片的流里写明要裁掉画面的左边或上边。在苹果系统上，这种影片用 FFmpeg 自己的解码器，因为 VideoToolbox 给出的画面裁错了位置。
  - 在 Mac 上，开放 GOP 的 H.264 每次跳转都要重开 VideoToolbox 解码器，以免旧参考画面弄坏新画面。跳到任意位置、解出那张画面要多久，在一台 M4 的 Mac mini 上量过，片子是 3840 x 2160、每秒 60 张、40 Mbit/s、每秒一个关键帧（各跳 12 次，取中间值）：这种 H.264 用显卡 266 毫秒，软件解码 124 毫秒；10 位的 HEVC 反过来，显卡 76 毫秒，软件解码 205 毫秒。所以在 H.264 里拖动找画面时不要开 `hardware`。
  - 设备在影片中途出错时，FFmpeg 自己的解码器从上一个关键帧接手，一直用到影片结束：画面不缺也不重复，只是下一张要多等一会儿，相当于从那个关键帧重新解码过来。为此 `Reader` 会保留从上一个关键帧起的数据包，最多 64 MiB；两个关键帧之间超过这个量时，`Reader::read_frame` 会返回设备的错误。
  - 用 VideoToolbox 和 CUDA 测过（Tesla T4，用的是 FFmpeg 6.1 和自带的这一份）。T4 解出的 H.264、VP9，以及 8 位和 10 位的 HEVC，和 FFmpeg 自己的解码器一个比特都不差；MPEG-2 和 Motion JPEG 有个别像素点最多差 11（满值 255）。T4 上测的是影片中途真实发生的故障，VideoToolbox 上是模拟的故障。VAAPI 和 Direct3D 11 还没有在真实设备上试过。
  - 它默认关闭：它省的主要是 CPU 的工作量，不一定更快。在一台同时忙着别的事的 Apple M5 Max 上，把 10 秒 3840 x 2160、每秒 30 帧的视频解成 RGBA：H.264 的 CPU 时间从 8.0 秒降到 0.9 秒，10 位 HEVC 从 26.2 秒降到 12.9 秒，但 H.264 并没有更早完成。帧是 `Bytes`，所以画面最后都会回到普通内存；在苹果系统上也[可以留在显存里](#画面留在显存里surfaces)。在 Android 上没有变化：MediaCodec 不在这几种之内。
- **网络**（`open_url`）：只有 `Reader`、`Writer`、`Remuxer` 和 `Transcoder` 的 `open_url` 会去连接别人。它们只用一份名单里的协议，播放列表、跳转或 `tee`（同时写到几个地方的格式）指向别处时也一样。不写名单，就由地址决定：比如 `https` 的地址绝不会转到 `http`。
  - 每个要等对方的调用，超过 `timeout_ms`（默认 10 秒，0 表示一直等）就放弃，返回 `NET_TIMEOUT`。还在打开时，别的线程可以用 `Cancel` 中止；打开之后用 `close`。
  - 连接断了，碰上的那次调用会报错，之后的每次调用也都报错，绝不会当成影片结束。有两种协议分不清是正常结束还是断了：等着别人推 RTMP 过来的 `Reader`，对方推完时得到 `Other(-5)`；SRT 结束时也是一个错误。这时最后几张画面可能会缺。用 SRT 和 UDP 发送时，`Writer` 在 `close` 之前刚发出的内容可能会丢。
  - MP4 和 MOV 的索引一般在文件末尾。有的服务器不能只取文件的一部分（不支持 HTTP Range，例如 `python3 -m http.server`），只会从头往后发，等索引来的时候，画面和声音已经过去了：影片能打开，`info` 给出索引里写着的内容（H.263 和 MPEG-4 Part 2 的画面大小不在里面，是 0），但一读就报 `Other(INDEX_LAST)`。先把文件下载下来再读，或者让索引排在开头：这里用 `index_first`，`ffmpeg` 命令用 `-movflags +faststart`。
  - 服务器让跳转到别的地址时，只在名单允许的协议内跟过去。FFmpeg 8.1 之前，从 `https` 跳到 `http` 虽然会被拒绝，但那时已经向 `http` 地址发过请求了。
  - 写到 `tee` 时，只要有一路输出失败，不管是一开始还是中途，整个 `Writer` 就以 `OUTPUT_FAILED` 失败，错误信息里写明是哪一路、为什么。允许某一路失败，就在它前面写 `[onfail=ignore]`：其他几路会继续；它只是卡住时也一样，等过了 `timeout_ms` 就继续。全部失败时，`Writer` 也会失败。
  - 错误信息，以及 FFmpeg 在这些调用期间写的日志，提到地址时只写主机名：没有密码，也没有推流密钥。
  - 可以用 `has_protocol("srt")` 这样的写法查能用哪些协议。自带的四份都能用 RTMP 推流和拉流，除 `slim` 外都有 RTSP。macOS 和 Windows 上还带 TLS，能用 `https`、`rtmps`，有 RTSP 的也能用 `rtsps`。Linux 上不带 TLS。四份都没有 SRT、RIST。自己编的 FFmpeg 可能只支持读或写，能用其中一种，`has_protocol` 就返回 `true`。比如 RTMP 拉流要能解封装 FLV，推流要能封装 FLV。缺了所需的那一种，`open_url` 会在连接前报 `NET_NO_PROTOCOL`。
  - 浏览器里没有这个功能。
- **按需取数据（`Feed`）**：这时 FFmpeg 不连接任何人，所以向谁要数据只由你的程序决定。放在 `Feed` 里的播放列表会被拒绝，和从内存打开时一样：[`ffmpeg_stream`](../ffmpeg_stream/README.zh.md) 用同样的方式播放 HLS 和 DASH。总大小必须事先知道。`Reader::open_feed`、`read_frame` 和 `seek` 会等取数据的线程：绝不要在那个线程上调用它们，也不要在不能等待的线程上调用。如果那个线程没了或卡住了，等到 `timeout_ms`（默认 30 秒）内没有来任何需要的数据，它们就返回 `FEED_TIMEOUT`；只要来了一个需要的字节，就重新计时。调用 `Feed::fail` 之后，会立即返回 `FEED_FAILED`。这类失败绝不会被当成影片结束，而且这个 `Reader` 从此一直是失败状态。浏览器里没有这个功能。
- **先读声音**。播放器只有一个读取器，手里已经有足够的画面时，可以调用 `read_sound(max_bytes, false)`。路过的画面先存成压缩包，等下次要画面时再解码。每包多算 1024 字节，最后一包可能使总量超过 `max_bytes`。拿到 `Later` 表示要等新数据，拿到 `Full` 要先取走一些画面。改传 `true` 会等新数据，除 `Feed` 外，压缩包存满时可以先给静音。只有画面没有声音，过了 10 秒（传 `true` 时是 2 秒，`Feed` 不论下载快慢都是 10 秒）也可能给静音。静音覆盖的那段声音再来就跳过。几段录像首尾相接、其中一段没有声音时，会先给出这一段的静音，再给下一段的声音，每段声音都配着自己的画面。每段录像的时间都从头算，所以每拿到一张画面或一段声音，用 `Reader::recording` 问它是第几段的。`Over` 只表示声音结束了。跳转会清掉暂存的包，只有往前走的 `Parts` 例外。浏览器里没有这个接口。
- **按顺序送数据（`Parts`）**：用于从第一个字节到最后一个字节依次到来、谁也不知道总大小的输入，例如网络流里一段接一段的分片：用 `Parts::give` 送进去，用 `Reader::open_parts` 读（支持 MPEG-TS、分段 MP4、ADTS、MP3，写了 `input` 时还有没有文件头的裸数据）。`give` 从不等待，所以要看着 `Parts::waiting`，别让内存无限增长；每用完一段，`Bell`（用来叫醒等待线程的铃）会响一次。在这种输入上，`seek` 只能往后跳，`info` 也不知道总时长。`ffmpeg_stream` 就是用它做的。
- **去某个位置的路上**：`seek` 之后，要从前面的关键帧开始一张一张解过去，4K 影片可能要一秒多，`read_frame` 和 `read_decoded` 要等那个位置的画面出来才返回。`Reader::read_step` 每解一张就返回一次，路过的给 `Step::Passed(pts_us, duration_us)`，不拷贝也不转换。这样用户拖进度条时，播放器马上就能 `seek` 到下一处，也可以先显示刚路过的那一张：用 `Reader::read_passed` 拿。`seek` 到片尾后面时，等 `read_step` 返回 `None`，它给的就是影片的最后一张。
- **转色前跳过过期画面**：`Reader::set_video_skip_before(Some(min_pts_us))` 会在 GPU 回读、色彩转换与 RGBA 分配之前丢弃结束时间（`pts_us + duration_us`）不晚于 `min_pts_us` 的视频帧，不影响音频，也不破坏参考帧（含 B 帧），并保留最近跳过的末帧以保证片尾仍能停在最后一张画面。传 `None` 或调用 `seek` 会清空门槛。用 `Feed` 拼接录像时，如果一帧的开始时间比上一帧的结束时间早了一秒以上，也会清空门槛，让下一段可以从零开始。`Reader::take_skipped_video()` 返回并清零已跳过的帧数。当解码本身慢于实时时，`Reader::set_video_discard`（`VideoDiscard::NonRef`、`Bidir`、`NonIntra`、`NonKey`、`All`）可让解码器跳过不需要的帧（VP9、AV1 几乎没有非参考帧，应直接跳关键帧；`seek` 会重置为 `Default`），`Reader::seek_keyframe_after(min_pts_us)` 则直接向前跳到不早于 `min_pts_us` 的首个关键帧而不做逐帧追赶（若无更晚关键帧或输入不可跳转，返回 `Ok(false)` 且不改变当前位置）。
- **没有的**：把图片形式的字幕（PGS、DVD、DVB）读成文字，因为这里不认图片里的字。它们可以[画到画面上，也可以读成图片](#图片形式的字幕subtitlereader)，还可以原样复制。

### 从文件到文件（`transcode`、`Transcoder`）

- **跟着原片的**：尺寸；帧率，不均匀的也一样；编码器支持时的色彩位数和 4:2:2、4:4:4；颜色标记和 HDR10；隔行；不是正方形的像素；声道的排列；语言、标签和章节。只有手机的旋转标记会去掉，因为画面已经转正了。拍摄地点的标签（`location`）也会留下：在 `Output` 里写 `keep_metadata: false`，标签和章节就都不带。
- **原样复制其中一条**：把画面、声音或某一条音轨的编码器写成 `"copy"`，它就原样过去，没有损失，其余的照常编码。对这样的流再写尺寸、码率、选项或滤镜，都是 `BadArg`；这种格式放不下它的编码，返回 `COPY_CONTAINER`。画面是复制的时候，和 `remux` 一样只能从关键帧开始：整个影片从 `start_us` 之前的那个关键帧开始。在 `Clip` 里写 `hide_before_start`，播放器仍会从你要的时间开始放（限 MP4 和 MOV），藏起来的内容还在文件里。
- **字幕、封面、附件**：不写 `map` 时，画面会带上第一条这种格式放得下的字幕，需要时转换格式；只有声音的 Matroska 和 WebM 也会带，和 `ffmpeg` 一样。有三种输出这时不带：自己的 `config` 里写了字幕的，用 `concat` 接起来的，写进 `Outlet` 的。写了 `map`，就要自己写上字幕（`"0:s"`）。格式能放封面就带封面；带 ASS 字幕时，附带的字体也一起带上。写 `keep_metadata: false`，封面和附件就不带。
- **不带过去的**：输入里的其他数据。一次写出很多文件的格式（`hls`、`dash`）是 `BadArg`，请用 `Writer`。
- **想用 NVIDIA 显卡编码，写 `h264_nvenc`**：30 秒 1080p 转 720p，从 14.3 秒降到 1.7 秒（Tesla T4，处理器两个核）。只写 `Hardware::Auto` 不会换编码器，显卡只负责解码（[详见下文](#nvidia-显卡)）。
- **硬件端到端转码**：在 `Clip` 上写 `hardware: ffmpeg::Hardware::Auto`（或在 `transcode` 上写 `hardware=ffmpeg::Hardware::Auto`），并在 `VideoConfig.encoder` 写明硬件编码器——例如：
  - Mac：`ffmpeg::transcode("in.mp4", "out.mp4", video=Some(ffmpeg::VideoConfig::{ ..ffmpeg::video_config(), encoder: "hevc_videotoolbox" }), hardware=ffmpeg::Hardware::Auto)`
  - [NVIDIA 显卡](#nvidia-显卡)（Linux 和 Windows）：`ffmpeg::transcode("in.mp4", "out.mp4", video=Some(ffmpeg::VideoConfig::{ ..ffmpeg::video_config(width=1920, height=1080), encoder: "h264_nvenc" }), hardware=ffmpeg::Hardware::Auto)`
  解码器和编码器在同一张卡上、且没有用户滤镜、旋转、裁剪或色彩转换时，画面直接留在显存里不经过内存来回拷贝（NVIDIA 的 `scale_cuda` 与 Linux 的 `scale_vaapi` 也在显存内缩放；Mac 改尺寸时会取回内存走软缩放，保证像素偏移 `< 0.1 px`）。在 Mac（M5 Max）上开启 `Hardware::Auto` 可省 66%–95% 处理器时间：同尺寸 4K H.264 → 4K HEVC 耗时基本持平（1.04 倍），4K 10 位 HEVC 缩到 1080p H.264 反而快 1.75 倍，但 1080p H.264 缩到 720p H.264 因需取回内存软缩放，用时会多 41%（802 → 570 fps），因此默认仍为 `Hardware::Off`。硬件解码中途出错时自动无缝退回软解，成片帧数、时间戳和画面不变。`Transcoder::hardware()` 返回 `{ decode, scale, encode, zero_copy }`。`decode` 和 `encode` 说的是实际由谁来做，和解码器、编码器叫什么名字无关：芯片做不了、改由苹果软件来做的，都是 `false`；Windows 上的 `h264_mf` 是微软的软件编码器，所以 `encode` 是 `false`。写 `options: [("hw_encoding", "1")]`，`h264_mf` 就用显卡来编，没有能用的显卡会报错；这一项还没有在有显卡的 Windows 上试过。
- **选哪条流**：不写 `map` 时，和 `ffmpeg` 一样，选画面最大的视频和声道最多的声音。
- **画质**：没写 `bit_rate`，也没写编码器的画质选项时，和 `ffmpeg` 一样用编码器自己的默认值。`mpeg4`、`libopenh264`，还有系统和显卡的编码器，默认值都是不管多大尺寸用同一个很小的码率；对它们，这里按尺寸和帧率给一个合适的码率，或者按画质来编（见 [H.264](#没有-x264-时的-h264)）。
- **没有这个编码器**：没写 `encoder` 时，用 FFmpeg 给这种容器选的编码器；这份 FFmpeg 里没有它，就返回 `NoCodec`。自带的 FFmpeg 里没有容器默认的编码器时，会改用 H.264 和 AAC，例如用精简版写 Matroska 的声音。
- **单数的尺寸**：H.264 和 HEVC 用常见的颜色格式时，宽和高必须是双数，否则编码器拒绝。`scale=-2:720` 算出来的宽是双数；`crop=trunc(iw/2)*2:trunc(ih/2)*2` 会裁掉多出来的一行或一列。
- **不均匀的时间**：会对齐到 FFmpeg 认出的帧率上，一张画面最多挪两格；写 MP4 时，7.0 之前的 FFmpeg 会重复上一张画面来填满空档。写 `variable_rate: true`，时间就原样保留。
- **文件**：每个输出先写在目标旁边，全部完整了才换过去。出错、`close` 或者磁盘写满时什么都不留下，原来就有的文件也不变；`Transcoder::measure` 写的统计文件也一样。某个输出一点内容都没等到（比如全被滤镜去掉了），也算出错（`COPY_EMPTY`），这时所有输出都不留。`stop` 让影片到此为止，得到的是完整的文件。
- **损坏的输入**：解码器认不出某一小段时，`step` 返回 `InvalidData`；再调用它，就跳过那一小段接着做，和 `ffmpeg` 命令一样。`transcode` 和 `run` 到这里就结束。解码器自己掩盖过去的损坏不算错误。挨得很近的几处损坏可能合成一次报。录像开头、第一张完整画面之前的内容会直接跳过。
- **中途断掉的输入**：算错误，但会先把完整的部分全部转完，`step` 才返回 `INPUT_CUT`。这时 `close` 什么都不留，`stop` 会留下转好的部分（[详见下文](#断掉的文件input_cutkeep_cut)）。`transcode` 和 `run` 到这里就结束，不留文件。
- **输入是网络地址**（`Transcoder::open_url`）：只能有一个，只连接一次，来什么就读什么，所以不能只要中间一段。已经在播的流，从收到的第一个关键帧开始，时间算作 0。`step` 等待的时间不会超过给它的时间。连接断了，或者 `timeout_ms` 内什么都没来，会先把收到的全部转完，之后每次 `step` 都返回原因；这时调用 `stop`，后面的几次 `step` 就把文件写完整，直接 `close` 则删掉。中途调用 `stop` 就不再往下读，后面的几次 `step` 把已经收到的转完；但如果用了没有尽头的滤镜（`apad`、`tpad`、`loop`、`aloop`，或自己产生画面声音的），文件就到当时已经转完的地方为止。怎么分清是结束了还是断了，章节怎么处理，都和[复制一个地址](#复制一个地址里的内容remuxeropen_url)时一样。
- **线程和内存**：读和滤镜各用一个自己的线程，编码在 `step` 里做。不管影片多长，滤镜前面最多等着 8 张画面，编码器前面也最多 8 张。没人调用 `step` 时，全都停着。
- **和 `ffmpeg` 命令不一样的有四处**：写 MP4 和 MOV 时字幕会自己带上，命令要写 `-c:s mov_text` 才带；输入是 MP4 时，它的格式标记（`major_brand`）不会抄进 Matroska 文件；从 MPEG-TS 里截取的声音每个采样都准确，而命令偶尔会差 1；有些文件把声音放在同一时刻的画面前面（很多 WMV 就是这样），从中间截取时声音照样是全的，而命令（`-ss`）会丢掉开头的一段，最多好几秒。逐字节比较整个文件用的是 FFmpeg 7.1；6.1、8.0、9.1 比的是每个包和每个时间，也都相同，只有 9.1 的命令把 FLAC 切得更短。截取处的一点小缺口也和命令一样：从中间截取的声音会晚一点才开始。AAC 用 FFmpeg 9.0（自带的就是这一版）时最多晚 21 毫秒（在 9.0.3 上量的；8.1 只有从 Matroska 里截取时才会晚，6.1、8.0、9.1 都不会）；Opus 在这几个版本上最多都晚 7 毫秒。原因是 FFmpeg 的解码器把只该在文件开头去掉的那一段，在截取处也去掉了。
- 浏览器里没有这个功能。

### 没有 x264 时的 H.264

平时用 `ffmpeg` 命令，H.264 多半是 x264 编的。x264 是 GPL 许可，带着它发布的程序自己也得是 GPL，所以默认带的 FFmpeg 里没有它。你的程序可以是 GPL 的话，写 `prebuilt = "gpl"`，[换成带 x264 的那份](#带哪一份-ffmpeg)：这里的 H.264 也就由 x264 来编，这一节不用再看。其他几份里，不写编码器名字时，用的是：

| 系统 | 编码器 |
| --- | --- |
| macOS | `h264_videotoolbox`，系统自带 |
| Windows | `h264_mf`，系统自带（Media Foundation）；系统里没有时用 `libopenh264`，例如 Windows Server 和 N 版 |
| Linux | `libopenh264` |

要用显卡来编，得写明编码器的名字：Linux 上是 `h264_vaapi`，Linux 和 Windows 上都有 [`h264_nvenc`](#nvidia-显卡)。

同样大小时，它们大多画质不如 x264，所以默认多给一些码率。下面拿 `ffmpeg -i in out.mp4`（x264）的结果来比，用了三段 1920x1080 的影片，长 5 到 10 秒。VMAF 表示保留了多少原片的画质，满分 100：

| VMAF，大小是 x264 的几倍 | 动画 | 奔跑的人群，细节很多 | 拖拉机 |
| --- | ---: | ---: | ---: |
| x264 | 96.0 | 93.4 | 100.0 |
| `h264_videotoolbox` | 93.3, 1.4 倍 | 99.3, 2.8 倍 | 100.0, 1.7 倍 |
| `libopenh264` | 94.2, 1.6 倍 | 90.3, 1.2 倍 | 100.0, 1.8 倍 |
| `h264_mf` | 92.6, 1.8 倍 | 99.6, 2.7 倍 | 99.9, 1.8 倍 |
| `h264_nvenc` | 96.2, 1.4 倍 | 91.9, 0.9 倍 | 99.9, 0.9 倍 |

也就是说，文件是 x264 的 1.2～2.8 倍大，用 `h264_nvenc` 是 0.9～1.4 倍；画质最多比它低 4 分，有时更好。在 Tesla T4 上测 `h264_nvenc` 时，用 x264 重编了一次动画作对照，得了 96.1 分。`h264_videotoolbox` 是在 Apple 芯片的 Mac 上测的；Intel 的 Mac 不能按画质来编，会按尺寸和帧率给码率，这种情况没有测过。想自己定码率，就写 `VideoConfig.bit_rate`。想要文件最小，用 [AV1](bundled/README.md#av1)（英文）：`encoder: "libsvtav1"`，除了 `slim`，每一份里都有；你的程序可以是 GPL 的话，也可以用 x264。

**画面最大能多大**：在 Mac 上，宽或高超过 4096 时，编码的不再是芯片，而是苹果的软件编码器，按码率来编，慢一些（试到 7680x4320）。编成 HEVC 时，芯片收得下这么大的画面，写 `encoder: "hevc_videotoolbox"`：3 秒 5120x2880、每秒 60 张的画面，这样编用了 4 秒；用苹果的软件编成 H.264，用了 22 秒和 27 秒；用 x264 的默认设置，用了 15 秒和 14 秒（在一台同时忙着别的事的 M5 Pro 上各试两次）。在 Windows 上最大 8192x4320，竖着也行（在 Windows 11、Windows Server 2022 和 2025 上量的，更老的可能小一些）。在 Linux 上，还有系统不带编码器的 Windows 上，像素总数最多和 4096x2304 一样多，竖着也行。更大的，例如 Linux 上的 5K 录屏、8K 影片，会报错，并告诉你怎么办：先缩小，`filter="scale=3840:-2"`；或者改用 AV1，`encoder: "libsvtav1"`（`slim` 里没有）；或者用 x264，它没有这个限制，写 [`prebuilt = "gpl"`](#带哪一份-ffmpeg) 或者用[系统里的 FFmpeg](#用系统里的-ffmpeg)。太小的也不行：`libopenh264` 至少要 16x16；`h264_mf` 的宽和高都要超过 32，不够时，报错会叫你改用 `libopenh264`。

### NVIDIA 显卡

在 Linux 和 Windows 上，自带的 FFmpeg 也能用 NVIDIA 显卡解码、编码和缩放。除了 NVIDIA 自己的驱动，什么都不用装；要编码的话，驱动在 Linux 上要 520.56.06 或更新，在 Windows 上要 522.25 或更新。程序要用硬件，或者问到下面几个编码器时，才会去找它。没有显卡，或者显卡、驱动太旧，影片就和以前一样由处理器来解、来编，也不会打印任何东西。

```pion
// The card where there is one that encodes H.264, else what this system has
let encoder = if ffmpeg::has_encoder("h264_nvenc") { "h264_nvenc" } else { "" }
let video = ffmpeg::VideoConfig::{ ..ffmpeg::video_config(width=1280, height=720), encoder }
ffmpeg::transcode("in.mp4", "out.mp4", video=Some(video), hardware=ffmpeg::Hardware::Auto)?
```

- **编码**：写明编码器的名字才会用显卡：`h264_nvenc`、`hevc_nvenc`，较新的显卡还有 `av1_nvenc`。这台机器的显卡能不能编，问 `has_encoder`：它会试着打开一次，要半秒左右，能用就记住。用不了还写它的名字，就会报错并说明原因，不会换成别的编码器。
- **画质和颜色**：没写 `bit_rate` 时按画质来编。`h264_nvenc` 的实测[在这张表里](#没有-x264-时的-h264)。`hevc_nvenc` 用同样三段影片测，是 95.5、86.9、99.5，文件是 x264 的 0.9、0.7、0.7 倍：最多比 x264 低 7 分；比 `ffmpeg -c:v libx265` 默认编出来的高 3～4 分，文件是后者的 1.2～2.3 倍。想要更好的画质，就写 `bit_rate`，或者写 `options: [("cq", "24")]`，数字越小画质越好。HDR 影片请写 `hevc_nvenc` 或 `av1_nvenc`，它们会保留 10 位；`h264_nvenc` 只编成 8 位。
- 在 NVIDIA L4 上，**`av1_nvenc`** 按默认画质（`cq=32`）编同样三段影片，VMAF 分别为 96.6、89.8 和 99.9，文件大小分别是 x264 的 99%、73% 和 71%。其中奔跑的人群那段，文件小了 27%，画质低了 3.6 分。
- **解码**：`Hardware::Auto` 会把机器上其他设备不解的影片交给它（先问 VAAPI 和 Direct3D 11）；写了它的编码器时，全都交给它。它能解 H.264、H.265、VP8、VP9、MPEG-2、MPEG-4、VC-1 和 Motion JPEG，具体看显卡。AV1 总是由处理器来解。
- **解码和编码都用它**，最快：画面一直留在显存里，缩放也在那里做。1920x1080 缩到 1280x720，30 秒、每秒 30 张的影片，Tesla T4 用了 1.7 秒，那台机器自己的两个核用了 20.4 秒。在一台机器上第一次用显卡缩放，要多等 1 秒左右：驱动要先编译缩放用的程序，编好就留着，以后不用再等。只取一张画面，用显卡不划算：第一张要等 0.44 秒，不用显卡是 0.10 秒。
- **同时编好几部**：很多显卡同时只能编几部，所有程序加在一起算。再多一部就会报错，并说明是这个原因。
- **在容器里**，显卡的驱动要带上管视频的部分，Docker 里写 `NVIDIA_DRIVER_CAPABILITIES=compute,video,utility`。没带的话，这几个编码器就算没有。
- **许可**：里面有四个源码文件是 NVIDIA 的：头文件 `dynlink_cuviddec.h`、`dynlink_nvcuvid.h`、`nvEncodeAPI.h`，还有 FFmpeg 里的 `vf_scale_cuda.c`。四个都按 MIT 许可带着：谁都可以用、可以改、可以转发，闭源的程序也行，只要带上许可的原文。`pionc build` 会把原文放在你的程序旁边，就是 `licenses/ffmpeg/nvidia.txt`。显卡驱动不在里面。
- 在 Linux x86-64 上用 Tesla T4 和 L4 都测过 H.264 和 HEVC。T4 不能编 AV1。在 L4 上，`full` 和 `slim` 都能编 AV1，包括 10 位的 PQ 和 HLG。Windows 和 Linux arm64 上还没用 NVIDIA 显卡测过。

### 不重新编码的复制（`Remuxer`、`remux`）

- **输出**：先写到旁边的 `<path>.<random>.part`，全部完成后才改成正式的名字。取消或失败后，这个临时文件会被删除，原来那个路径上的文件不受影响；只有进程被强行杀掉时，才会留下 `.part` 文件。输出可以就是其中一个输入。如果那个路径是符号链接，它会被新文件取代，它指向的文件保持原样；指向的不是普通文件时会拒绝。
- **片段的开头**：视频只能从关键帧开始：你要的那一刻正好有关键帧，就从它开始；没有，就从之前最近的那个开始。声音也从同一处开始。实际位置以 `starts` 为准。`keyframes` 列出可见的关键帧；`keyframe_before` 返回解码那一刻的画面所需的关键帧，即使它被 MP4 或 MOV 编辑表隐藏。有多段编辑的 MP4/MOV，或画面显示时间早于解码时间的文件，复制可能从另一个关键帧开始。有些画面显示在这个关键帧之前，却要靠已经剪掉的内容才能解码（这叫「开放 GOP」），它们会被去掉。
- **准确的开头**（`hide_before_start`，默认关闭）：文件仍然从关键帧开始，只是用 MP4 的编辑列表（文件里告诉播放器该放哪一段的记录）让播放器从 `start_us` 那张画面开始放，声音也一样。**前面的内容仍然在文件里。它只是不给观众看，并没有删掉：谁都能把它取出来，不理会编辑列表的播放器还会直接放出来。绝不能用它剪掉隐私内容；要剪掉，就把那一段重新编码。** 只有第一个片段可以这样做（否则 `COPY_HIDE_LATER`：编辑列表如果用在文件中间，每个接头处都会停顿），而且只有 MP4 和 MOV 可以（否则 `COPY_MP4_ONLY`）；做不到时，它不会悄悄退回到关键帧。在有多段编辑的 MP4 或 MOV 里，如果 `start_us` 落在某段编辑的最后一张画面里，成片可能从下一段的第一张画面开始，最多晚 100 毫秒；`Remuxer` 的 `starts` 会给出实际位置。
- **一个文件里有几条视频流**（0.41.4 起）：片段从哪里开始，由第一条决定。用 `hide_before_start` 时，其余几条也从片段开头就有画面：它第一张画面所需的关键帧会一起放进文件，和第一条的一样藏着。如果它在片段开头还没有画面，第一张画面可能提前出现，最多提前 100 毫秒；要再过更久才有画面，或者原片的编辑列表在这个关键帧后面还藏着画面时，它才从下一个关键帧开始。不用 `hide_before_start` 时，片段开头之前就放完的画面不会带进来，所以其余每条从片段开头起、它自己的第一个关键帧开始，可能晚一些。开头那一刻还停着的画面如果本身就是关键帧（比如幻灯片），也算，会从片段开头起就显示：限 MP4 或 MOV 的第一个片段，原片是 MP4、MOV 或 Matroska。**某条视频流在片段里有画面、却没有关键帧可以用来开头时会报错**：`step` 或 `run` 返回 `COPY_NO_KEYFRAME`，不留下文件。片段之前就出现、到片段里还停着的画面也算，哪怕 FFmpeg 显示的和编辑列表写的不是同一张。这时可以用 `hide_before_start`（限 MP4 或 MOV 的第一个片段），换一个开头或结尾，不要这条流（`Streams::Only`），或者重新编码它。`Transcoder` 里写 `"copy"` 时也是这样。
- **片段的结尾**：从 `end_us` 起显示的画面会去掉。例外：结尾之前的 B 帧要靠后面那一张才能解码，所以到那一张为止的会留下（一般是 1 到 3 张）。
- **会读多远**（0.41.4 起）：一般从片段开头的关键帧读到片段结尾。但有些编码器会先攒一批画面再编（x264、SVT-AV1），所以在 Matroska 文件里，每秒只有一张画面或更少的流，画面会排在同一时刻的声音后面，最多差一分钟。这时会一直读到每条流都给出片段里的全部内容为止，所以剪很短的一段也可能要读很多。
- **拼接**：每个片段都要有第一个片段的那些流，并且编码、尺寸、像素格式、颜色标记、旋转、声音格式（两个文件都写明了声道布局时也会比较）和编码头信息都相同；否则会用 `JOIN_*` 错误码说明哪里不同，而且什么都不写。同一次录制、同一种相机设置或同一次导出的片段，通常符合要求。后面的片段如果是 H.264 或 HEVC，还必须从 IDR 画面开始（IDR 是一种彻底的关键帧，它后面的画面不会参考它前面的）：如果从开放 GOP 的关键帧开始，解码器会接着用上一个片段的画面去解（`JOIN_OPEN_GOP`）。
- **其他文件的声音和字幕**（`tracks`）：和所有片段同时播放，在新文件里排在片段自己的流后面；从 `offset_us` 开始，到最后一个片段结束时为止。`offset_us` 为负数时，字幕会从它那个文件的开头读起，因为很早开始的一条可能还没结束。片段自己有声音时，播放器默认放的是它：用 `streams=Streams::Video` 可以去掉。这里不会循环、不会淡入淡出、也不会混音：要这些效果，就像上面说的那样重新编码声音。
- **时间**：只要封装格式允许，都从 0 开始，不管输入自己的时钟是多少（MPEG-TS 的时钟每 26.5 小时归零一次，也没问题）。片段相接的地方，下一段从上一段画面结束时开始，声音连续不断；声音相对画面的偏移不到半个数据包（AAC 是 11 毫秒），而且不会随片段增多而累积。
  - 如果一个片段里的解码时间往回跳超过一秒，或者按这些时间会得到超过 35 年的文件，就当作 `InvalidData` 拒绝。**时钟被往回拨过，不一定都能这样查出来**：两张画面之间本来的间隔，会掩盖掉同样多的回跳；而 Matroska 不存解码时间，只能从显示时间推算。如果画面之间隔着好几秒（幻灯片、延时摄影、某些监控摄像头），复制可能成功，但画面会互相重叠：测到的例子里，一个 MPEG-TS 文件每张间隔 1 到 12 秒、时钟回拨 11 秒，重叠了 9.2 秒；一个 Matroska 文件每 3 秒一张、回拨 6.1 秒，重叠了 3.1 秒。
  - 声音中间的空白保持在原处。只有一种例外：MP4 或 MOV 里，有些编码的数据包不写明自己有多长（QCELP、EVRC、没有普通核心部分的 DTS），如果片段正好从空白中间开始，声音可能晚好几秒。
- **会保留的**：旋转、颜色标记、HDR 信息、像素形状、每条流的语言和其他标签；标题，以及输出格式认识的其他标签；章节会随片段一起剪切和移动。MP4、M4A、MP3、FLAC 和 Matroska 里的封面也保留。给了 `metadata` 时，就用它代替片段自己的标签、章节和封面。
  - 封装格式能直接放下的字幕会保留（不做转换；MPEG-TS 能放 DVB 字幕和图文电视）。片段结束时还在显示的字幕，随片段一起结束，不会推迟下一个片段。后面还有片段时，字幕在实际复制的画面和声音结束时结束，即使它们比你要的结尾更早结束。这个位置在加入下一个片段时，从结尾附近的数据包里读出；读不出来（例如没写总长度的直播录像），就把整个片段再读一遍。
  - PGS 字幕（蓝光）是例外：每条后面跟着一条空的，用来把它从屏幕上去掉。如果片段正好在两者之间结束，这条字幕会一直显示到下一条出现，也就是会盖在下一个片段上。
- **会丢失的**：其他封装格式里的封面、其他数据轨（时间码会保留，[见下文](#标记附件和时间码dispositionsattachments)）、Matroska 以外的附件、输出格式没有地方放的标签（QuickTime 自己的那些，`com.apple.*`），以及除第一个以外所有片段的标签和封面。写了 `metadata=Some(..)`，文件原来关于自己的说明就一点都不留，但每条流保留自己的标签。如果某个片段的文件没有确切写明总长度（Matroska 里的直播录像、某些 MPEG-TS），它后面那些片段的章节也会丢：写的时候还不知道该放在哪里。Matroska 的时间会四舍五入到毫秒。FFmpeg 5.1 不会把旋转写进 Matroska（6.1 会）。
- **原来就藏着的开头与多段编辑列表**：MP4 编辑列表在开头藏起来的画面，如果输出是 MP4 或 MOV，而且它们排在最前面，就继续藏着。`Remuxer` 把这样的开头复制到其他容器（如 Matroska 或 MPEG-TS）时会显示这段开头画面，并用小于 0 的 `starts` 告知；`Transcoder` 没有 `starts` 可告知这段偏移，因此把带隐藏开头的视频直拷到 MP4/MOV 以外的容器时（即便只有一段编辑）也会报 `COPY_EDITS` 拒绝；如果这条视频在片段里一张画面也不显示，就只复制其余的流，不报错。如果一个片段的画面全被编辑列表藏着（比如影片开头先有声音、后有画面），`Remuxer` 只复制它的声音，下一个片段接在声音后面：第一个片段只在输出 MP4 或 MOV 时这样，后续片段不限容器；没有声音时报 `COPY_EMPTY`。有多段编辑的影片（或拼接里的后续片段），只要剪口落在单一段内，或跨段时既不会露出编辑表永久隐藏的画面也不会在显示时间上往回跳，仍可零拷贝直接复制；凡是会在段间（或后续拼接片段里）露出永久隐藏画面、或跨编辑段往回跳导致时间线无法靠直拷还原的，`Remuxer` 和 `Transcoder` 都会在 `step`/`run` 复制到该处时直接报 `COPY_EDITS` 拒绝（并删除未写完的临时文件）。这类范围请解码后重新编码。有一张藏着的画面不算错误：某段编辑停在 B 帧中间、片段里又不再有这条视频的画面时，最后几张 B 帧解码要用的那张靠后的画面会一起留下来；输出到带编辑列表的 MP4 或 MOV 且后面不再接其他片段时会把它藏住（0.41.5 起；调用方若传了 `movie_timescale`，可能会被放大为自身的倍数以对齐视频轨道的时间刻度），但轨道每秒不足 1000 格（例如 `video_track_timescale=600`，会露出最后一格）或输出没有编辑列表（分片、`use_editlist=0`，会一直停到片尾）时除外。输出到其他容器或后面还有片段时只在片段末尾显示最后一格；但 `Transcoder` 输出到 Matroska 或 MPEG-TS 且声音比画面更长时、以及后面片段的画面更晚才开始时，会一直停到声音结束或下一段画面出现为止。
- **会拒绝的**：带 B 帧的裸 H.264，以及 AVI 里带 B 帧的 MPEG-4 和 MPEG-2，它们的数据包没有时间（`COPY_NO_TIMES`；AVI 里的 H.264 和 HEVC，0.41.2 起可以复制）；把 FLAC 流的一部分写成 `.flac` 文件，因为它的帧带编号（`COPY_CONTAINER`：改用 `.mka` 或 `.mp4`）；MP4/MOV 编辑列表在复制范围内藏有无法隐藏的画面或跨段回跳导致无法无损还原的（`COPY_EDITS`：改用重新编码）；在片段里有画面、却没有关键帧可以用来开头的视频流（`COPY_NO_KEYFRAME`，见上文）；各条流在文件里离得太远，要在内存里等超过 64 MiB 才能等到对应画面的文件（`Limit`；文件本身可能没有问题）。
- **MP4 的索引**：默认放在末尾，和 FFmpeg 一样，所以网页要先去取文件末尾才能播放；服务器不能只取一部分时，`open_url` 就读不了（`INDEX_LAST`）。`index_first` 把它放到开头：为此文件会写两遍，第二遍在最后一次 `step` 里进行，可能和复制整个文件一样久（这时调用 `close` 也能停下）。只有 MP4 和 MOV 可以（否则 `COPY_MP4_ONLY`）。

### 断掉的文件（`INPUT_CUT`、`keep_cut`）

录像时程序崩溃、没电，或者下载中断，文件就会少掉后面一截。FFmpeg 会把断开的地方当成影片的结尾，什么也不说。这里不管用哪种办法读，都会报 `Other(INPUT_CUT)`：

- **`Reader`** 先给出所有完整的画面和声音，然后用 `INPUT_CUT` 代替 `None`，之后每次调用都一样；往回 `seek` 以后，可以照常再读。只剩一半的数据包会去掉，因为 FFmpeg 会把它解成一张花掉的画面。
- **`remux` 和 `Remuxer`** 报 `INPUT_CUT`，不留下任何文件；`message()` 会说明是哪个片段或哪条外加的流。
- **`remux_keep_cut`**，或者 `Remuxer::create(.., keep_cut=true)`，会复制到最后一个完整的数据包，再正常收尾。这时 `Remuxed.cut` 和 `CopyProgress.cut` 会告诉你后面丢了一段。断点之后的章节会去掉。拼接时，每个片段能复制多少就复制多少，后一个接着往下排。
- **只看用得到的部分**：在断点之前就结束的片段照常复制，不报错；只缺画面时，单独复制声音也不报错。
- **`Transcoder`** 先把完整的部分全部转完，其他输入也一样；然后 `step` 每次都返回 `INPUT_CUT`，`message()` 会说明是哪个片段。这时 `close` 什么都不留；`stop` 会留下转好的部分，`CopyProgress.cut` 是 `true`。**`transcode`** 直接报错，不留文件。

想留下还能转的那部分，这样写：

```pion
let t = ffmpeg::Transcoder::open([ffmpeg::clip("broken.mp4")], [ffmpeg::output("kept.mp4")])?
while match t.step() {
  Err(ffmpeg::FfmpegError::Other(ffmpeg::INPUT_CUT)) => t.stop().is_ok() // the steps from here on finish the file
  p => !p?.done
} {}
t.close()?
```

| 格式 | 什么时候看得出来 |
| --- | --- |
| 索引在开头的 MP4、MOV（`index_first`），写明了总长度的 Matroska、WebM | 总能看出来 |
| 分片的 MP4、MOV | 断在某一片的数据中间时。断在两片之间，或者断在下一片的说明里，看起来就是完整的文件；后一种情况，FFmpeg 9.1 可能根本打不开（`InvalidData`） |
| AVI、FLV | 断在一个数据包中间时 |
| 裸画面和裸声音（`raw_video`、`raw_audio`） | 断在一张画面或一个采样中间时 |
| MPEG-TS、边录边写的 Matroska（没写总长度）、MP3、AAC、FLAC、Ogg、WAV | 看不出来：它和一部完整但较短的影片一模一样 |

MP4 和 MOV 的索引通常在末尾。丢了索引，文件就完全打不开，`keep_cut` 也救不了。录像如果要经得起崩溃，请写成 Matroska，或者分片的 MP4（`movflags=+frag_keyframe`）。

网络地址（`Remuxer::open_url`）没有 `keep_cut`：服务器上的文件本身断了，`step` 会失败，和连接断开时一样（见[下一节](#复制一个地址里的内容remuxeropen_url)），调用 `stop` 就能留下已经收到的部分。它只会从头往后读，所以这时 Matroska 看不出断没断。

### 复制一个地址里的内容（`Remuxer::open_url`）

- **只有一个输入**，只连接一次，来什么就读什么：不能拼接，也没有 `Clip` 和 `Track`。可以写到文件，也可以送进 `Outlet`（`CopyTo`）。`Reader::open_url` 的规矩这里都适用：哪些地址可以信任、`network` 怎么设、有哪些错误。
- **开头**：已经在播的流，从收到的第一个关键帧开始，时间算作 0；它之前的画面不要，比它早 2 秒以上的声音也不要。如果服务器从头给一部影片，就保留原来的开头。`starts` 是空的。
- **结尾**：摄像头没有结尾。`Remuxer::stop` 可以在任何线程上结束复制，某次 `step` 正在等对方时也可以；之后的几次 `step` 把剩下的写完，最后一次是 `done`。还没复制到第一张画面就停下（只有声音的片子：还没复制到声音），`step` 返回 `COPY_EMPTY`。不用 `stop` 而直接 `close`，文件会被删除。
- **连接断了**，或者 `timeout_ms` 内什么都没来，这次 `step` 会失败，之后也不会再继续。已经复制的不会丢：先调用 `stop`，再一直 `step` 到 `done`。所以只有 `close` 或进程结束才会丢掉录像。进程结束时：MP4 的索引在末尾，这样的文件放不了；Matroska 和 MPEG-TS 写到哪里就能放到哪里，不过文件名还是 `.part`。
- **是结束了，还是断了？** 服务器说明了总长度的，放完就是 `done`。HTTP 没有说明长度、SRT，以及别人推过来的 RTMP，都分不清这两种情况，所以算作错误：用 `stop` 留下影片。
- **章节**：服务器给的影片里有章节，会一起复制。提前停下时，MP4 和 MOV 只写已经到了的章节；Matroska 会有全部章节，因为它一开始就写好了。
- **`dispositions`、`attachments`、`bsf`、`options` 和 `metadata`** 和复制文件时一样。时间码照服务器给的写，就算复制是从影片中间开始的也不改：输出开始写的时候，还不知道第一个关键帧在哪里。

### 复制时改数据包（`bsf`）

这里用的是 FFmpeg 的码流滤镜（bitstream filter），写法和它的 `-bsf` 选项一样：直接改压缩好的数据包，不解码也不编码。`remux` 和 `Remuxer::create` 接收一个列表，每一项写明新文件里的哪些流、用哪些滤镜。

下面先是改正写错的颜色标记（这个文件其实是 HDR10），同时去掉它的 SEI 附加信息；然后是取出不带封装的 H.264（裸流），以及转成 MPEG-TS，封装格式需要的转换会自动完成：

```pion
// A file that says the wrong colours (here: it is HDR10), without its SEI messages
let hdr = "h264_metadata=colour_primaries=9:transfer_characteristics=16:matrix_coefficients=9"
ffmpeg::remux("right.mp4", [ffmpeg::clip("in.mp4")], bsf=[("v", hdr + ",filter_units=remove_types=6")])?

// The bare H.264 of a file, and an MPEG-TS
ffmpeg::remux("out.h264", [ffmpeg::clip("in.mp4")], streams=ffmpeg::Streams::Video, bsf=[("v", "h264_mp4toannexb")])?
ffmpeg::remux("out.ts", [ffmpeg::clip("in.mp4")])? // what a container needs happens by itself, as ever
```

- **哪些流**：`""` 是全部，`v`、`a`、`s` 分别是全部视频、声音、字幕，`a:1` 是第二条声音，`2` 是第三条流，都按新文件里的顺序数。一条流符合好几项时，最后一项算数。一条流都对不上的写法是错误（`BSF_STREAM`）。封面从不过滤，也不计数。
- **滤镜的写法**：`name=option=value:option=value,name`，引号和反斜杠的规则和 FFmpeg 一样，每条流最多 16 个。`has_bsf` 可以查当前这份 FFmpeg 有没有某一个。
- **拼接的片段**：整条流从第一个片段到最后一个，都经过同一串滤镜。所以 `setts` 的 `N` 会一直数下去，它的时间以第一个片段的时间单位计。片段能不能接在一起，是在滤镜之前判断的：滤镜不能让两个不同的片段变得能接。
- **时间**：先剪好、排好各个片段，滤镜拿到的是这之后的时间，并且已经舍入到封装格式能存的精度（Matroska 是毫秒）。滤镜可以移动或丢掉数据包；但如果数据包没有时间、显示时间早于解码时间，或者往回跳超过一秒，就是错误（`BSF_FAILED`）；一条流什么都没剩下也是。不带数据的数据包会绕过滤镜，因为滤镜会把它当成结束；如果用的是会改时间或要等更多数据包的滤镜（`setts`、`dts2pts`、`pcm_rechunk`、各种合并的），遇到这种包就是错误。
- **封装格式里写的内容**会跟着流一起改，因为播放器首先相信 MP4 自己写的。视频的 `*_metadata` 滤镜会同步这些：颜色的原色、传输特性、矩阵和范围，像素形状（`sample_aspect_ratio`，MPEG-2 是 `display_aspect_ratio`），以及 H.264 和 HEVC 用 `crop_*` 之后的画面尺寸。其他选项（level、profile、帧率等）只改流本身。
- **错误**都是 `Other`，带有 `BSF_REFUSED`、`BSF_MISSING`、`BSF_OPTION`、`BSF_STREAM` 或 `BSF_FAILED`，`message()` 会说出是哪个滤镜、选项或流。除了最后一个，都在产生文件之前就会报告；任何一个都不会留下文件。

能用的滤镜如下。每一个都在 FFmpeg 5.1 到 9.1 的源码里读过：不会打开文件或连接、不会加载代码、不会按名字找编码器，也不需要设备。其他名字一律 `BSF_REFUSED`。

| 滤镜 | 做什么，选项可以是什么 |
| --- | --- |
| `apv_metadata`、`av1_metadata`、`h264_metadata`、`hevc_metadata`、`lcevc_metadata`、`mpeg2_metadata`、`opus_metadata`、`prores_metadata`、`vp9_metadata`、`vvc_metadata` | 改写头信息。选项是数字；`sei_user_data` 是写进流里的文字 |
| `aac_adtstoasc`、`h264_mp4toannexb`、`hevc_mp4toannexb`、`vvc_mp4toannexb`、`dump_extra`、`remove_extra`、`extract_extradata`、`av1_frame_merge`、`av1_frame_split`、`evc_frame_merge`、`vp9_superframe`、`vp9_superframe_split`、`vvc_frame_merge` 等 | 同样的数据换一种装法：用起始码还是用长度分隔，头信息放在数据包里还是旁边。选项是数字和开关 |
| `filter_units`、`h264_redundant_pps`、`chomp`、`dca_core`、`eac3_core`、`truehd_core`、`vp9_raw_reorder`、`mpeg4_unpack_bframes`、`pgs_frame_merge`、`dovi_rpu` 等 | 去掉某些部分，或者整理顺序。选项是数字 |
| `mjpeg2jpeg`、`mjpegadump`、`imxdump`、`mov2textsub`、`text2movsub`、`media100_to_mjpegb`、`ahx_to_mp2`、`mp3decomp` 等 | 把一种编码的一种形式变成另一种。封装格式能不能放，按变成之后的判断：用 `mov2textsub`，MP4 的字幕就能放进 Matroska |
| `setts`、`dts2pts` | 改时间。只有算术 |
| `noise`、`null`、`showinfo`、`trace_headers`、`dv_error_marker` | 故意弄坏数据、什么都不做，或者写到 FFmpeg 的日志 |
| 不允许：`lcevc_merge`，它要两条流；`eia608_to_smpte436m` 和 `smpte436m_to_eia608`，它们有一头是数据流 | |

和 `ffmpeg` 命令比较过（7.1.6，两边用同样的库）：31 条带 `-c copy -bsf` 的命令，涉及 H.264、HEVC、VP9、AV1、MPEG-2 和 AAC 等编码，以及 MP4、Matroska、WebM、IVF、MPEG-TS 和裸流。数据包逐字节相同；时间也相同，只有 MPEG-TS 转 Matroska 的一些声音差 1 毫秒。有五处是故意不同的：

| | `ffmpeg` 命令 | 这里 |
| --- | --- | --- |
| 滤镜处理某个数据包失败 | 继续，留下缺了这些数据包的文件；退出码可能是 0 | `BSF_FAILED`，不留文件 |
| 给不存在的流写了滤镜 | 不作声地忽略 | `BSF_STREAM` |
| 封装格式里写的颜色、形状和尺寸 | 颜色和尺寸只在某些版本、某些滤镜下会跟着改，像素形状不会 | 和流里写的一致 |
| 把 MP4 或 Matroska 转成 MPEG-TS 或裸流，用了 `h264_metadata` 等会产生起始码的滤镜，前面却没有 `h264_mp4toannexb` | 除非数据包里本来就有，否则文件缺少编码头信息，什么播放器都放不了 | 自动先加上 `h264_mp4toannexb`（以及 `hevc_`、`vvc_` 的） |
| `mov2textsub`、`text2movsub` | 什么流都收，编码名字也不改：文件说自己是 MP4 字幕，里面却是纯文字 | 只收对应格式的字幕，文件里写的和实际内容一致 |

MPEG-TS 装声音的方式和命令行的默认方式不同，用不用滤镜都一样：每个 PES 包（MPEG-TS 里的一层包装）只放一个声音数据包，相当于命令行加 `-muxdelay 0`。声音本身相同。

### 标记、附件和时间码（`dispositions`、`attachments`）

下面依次是：把第二条声音标成评论音轨，让第一条字幕自动显示，并放进字幕要用的字体；看一个文件有哪些标记；取出它的附件。

```pion
// The second sound is a commentary, the first subtitles are on by themselves, the fonts they need go in
let font = ffmpeg::attachment("Noto Sans.ttf", bytes) // its MIME type is told by the name; otherwise mime="..."
ffmpeg::remux("film.mkv", [ffmpeg::clip("in.mkv")], dispositions=[("a:1", "comment"), ("s", "0"), ("s:0", "default+forced")], attachments=[font])?

// What a file has
for s in ffmpeg::probe("film.mkv")?.streams {
  io_println(world, "\{s.index}: \{s.dispositions.to_array().join(", ")}")
}
for a in ffmpeg::attachments(ffmpeg::Source::File("film.mkv"))? {
  let data = ffmpeg::read_attachment(ffmpeg::Source::File("film.mkv"), a.index)? // never write to a path made of a.name
}
```

**编码标签**（`codec_tags`，对应命令行的 `-tag` / `-vtag` / `-atag` / `-stag`）：按流选择器指定写进容器的四字母标签（如 `[("v", "hvc1")]`、`[("v:0", "XVID")]`、`[("a", "mp4a")]`，`"0"` 表示由容器自行决定），在 `Writer`、`Transcoder`（重编码和 `"copy"` 均支持）和 `Remuxer` 上都能用。容器不接受该编码的标签时，会在创建输出文件之前报 `COPY_CONTAINER`；读回看 `StreamInfo.codec_tag`。

**标记**：文件用它说明一条流的用途，FFmpeg 叫 disposition，写法和它的 `-disposition` 选项一样：几个名字用 `+` 连起来；`+dub` 在输入原有的标记上加一个，`-dub` 去掉一个；`0` 表示一个都不要。给哪些流，写法和 `bsf` 一样，按它们在新文件里的位置（`v`、`a:1`、`s`、`2`，`""` 是全部）；有几条规则都符合时，以最后一条为准。没写规则的流保留原来的标记，只要封装格式有地方放。点名要一个封装格式存不下的标记，会得到 `DISPOSITION_FORMAT`；`ffmpeg` 命令则是一声不响地丢掉：

| 封装格式 | 能存下的 |
| --- | --- |
| Matroska | `default`、`forced`、`dub`、`original`、`comment`、`hearing_impaired`、`visual_impaired`；字幕还有 `descriptions` |
| WebM | `default`、`forced`；字幕还有 `captions`、`descriptions` 和 `metadata` |
| MP4 | `default`、`forced`、`dub`、`comment`、`hearing_impaired`、`visual_impaired`、`captions`、`descriptions` |
| MOV、M4A、3GP | `default` |
| MPEG-TS | 声音：`hearing_impaired`、`visual_impaired`、`clean_effects` |
| NUT | `default`、`dub`、`original`、`comment`、`lyrics`、`karaoke` |
| 其他 | 都存不下 |

- MP4 和 MOV 里总有一条默认的：同一类流一条都没标时，FFmpeg 会标上第一条。在 MP4 里，`hearing_impaired` 和 `captions` 是同一个标记，`visual_impaired` 和 `descriptions` 也是，所以读回来时两个名字都有。FFmpeg 5.1 能给 Matroska 里的 WebVTT 写上 `descriptions`，但读不出来，所以用 5.1 复制时会丢掉它。
- 下面这些同一条流只能有一个，再要第二个会得到 `DISPOSITION_FORMAT`：Matroska 的 `dub` 和 `original`（两个都有时，FFmpeg 一个也不写）；MPEG-TS 的那三个；WebM 的 `captions`、`descriptions` 和 `metadata`。
- `attached_pic`、`timed_thumbnails` 和 `still_image` 说的是这条流本身是什么，不能由你来写（`DISPOSITION_NAME`）。封面用 `Metadata.cover` 放进去。
- `tee`、`hls` 和 `segment` 按这张表算作都存不下，不管每一段是什么格式：去掉标记的规则可以用，其他的会得到 `DISPOSITION_FORMAT`。

**附件**是放在 Matroska 文件里的文件，通常是字体；其他封装格式放不了（`ATTACHMENT_REFUSED`）。

- 从 Matroska 复制到 Matroska 时，只要 `streams` 是 `Streams::All`，所有片段和 `Track` 的附件都会带过去。名字和内容完全相同的只放一份；名字相同、内容不同的两份都保留，先后排列，播放器用哪一份由它自己决定。`Streams::Only` 只带第一个片段里编号列出来的附件，`Video` 和 `Audio` 一个都不带。
- 新加的排在它们后面。名字以 `.ttf`、`.ttc`、`.otf` 或 `.otc` 结尾时，`mime` 可以不写；其他名字必须写。
- 一个文件最多放 256 MiB、1000 个附件；超出时什么都不写，`ATTACHMENT_LIMIT` 会指出是哪一个放不下。
- **附件的名字是文件里写的，可能是任何内容**，包括 `../../.bashrc`：绝不要用它拼出路径来写文件。`read_attachment` 最多读 `max_bytes`，不写就是 64 MiB。图片会作为封面读出来，不算附件：FFmpeg 就是这样读的。

**时间码**：片段从文件中间开始时，新文件的时间码就是它第一张画面的时间码。这张画面是片段实际开始的那个关键帧；用了 `hide_before_start`，就是你要的那一刻。它原来怎么存就还怎么存：在 MOV 和 MP4 里是单独的一条轨，在 Matroska 里是一个标签。每秒 29.97 和 59.94 张画面时跳过的号码（drop frame，最后两位数字前面是 `;`）按 SMPTE 的规则计算，23:59:59 之后回到 00:00:00。拼接时用第一个片段的。在 Matroska 里，写了 `metadata=Some(..)`，它就和其他标签一起被取代。内容不是时间码的，原样保留；有些 MPEG-2 和 H.264 还在画面数据里带着时间码，那个也不会改。

和 `ffmpeg` 命令比较（7.1.6，用的是同一套库；在五种封装格式里给声音和字幕试了 12 种 `-disposition` 写法，还有复制和添加附件、时间码）：54 个文件里，每条流的说明、数据包和附件都一样。有两个在这里被拒绝：MP4 的 `original` 和 MOV 的 `forced`，命令会去掉标记，什么也不说。时间码是 10:00:00:00 的文件从 1.5 秒处剪开，第一张画面其实是 10:00:01:11 那一张：命令写的仍是 10:00:00:00，这里写 10:00:01:11。

### 说明输入是什么（`input`、`raw_video`、`raw_audio`）

对应 `ffmpeg` 命令写在 `-i` 前面的内容：数据自己说不清是什么格式时，由你来说明；还可以按 FFmpeg 的名字给解封装器（负责拆开封装格式的部分）写选项。它填在 `ReadOptions`、`Clip` 和 `Track` 的 `input` 里。

下面依次是：读没有文件头的画面和声音；把两者原样装进一个文件；给某种封装格式写选项（文件自己能说明格式时，名字可以留空）；读编了号的图片 shot0001.png、shot0002.png……

```pion
// Pictures and samples without any header
let yuv = ffmpeg::raw_video("yuv420p", 1920, 1080, 30000, fps_den=1001)
let film = ffmpeg::Reader::open("camera.yuv", ffmpeg::ReadOptions::{ ..ffmpeg::read_options(), input: Some(yuv) })?
let pcm = ffmpeg::raw_audio("s16le", 48000, 2) // more than two channels: layout="5.1"

// Both into one file, as they are
ffmpeg::remux("both.mkv", [ffmpeg::Clip::{ ..ffmpeg::clip("camera.yuv"), input: Some(yuv) }], tracks=[ffmpeg::Track::{ ..ffmpeg::track("mic.pcm"), input: Some(pcm) }])?

// Options of a format, whose name may be left out where the file says it
let deaf = ffmpeg::input("", [("ignore_editlist", "1"), ("probesize", "10000000")])

// Numbered pictures: shot0001.png, shot0002.png, ...
let shots = ffmpeg::input("image2", [("framerate", "25"), ("start_number", "1")])
let row = ffmpeg::Reader::open("shot%04d.png", ffmpeg::ReadOptions::{ ..ffmpeg::read_options(), input: Some(shots) })?
```

- **没有文件头的数据**（`rawvideo` 和各种裸 PCM 格式）：必须写明尺寸、像素格式和帧率，或者采样率和声道数。不写的话，FFmpeg 会不作声地按每秒 25 帧或 44,100 Hz 处理，这里则是 `INPUT_OPTION`。读的时候，行与行之间没有空隙。写错了但长度刚好对得上，就查不出来：这种数据里没有东西可以核对。
- **数据不完整**是错误（`INPUT_CUT`），FFmpeg 则会把剩下的一截做成一个短的数据包。文件、字节和 `Feed` 知道总长度，打开时就会报告；`Parts` 和管道要到最后才知道，会先给出所有完整的画面和声音，再报告。复制时加上 `keep_cut` 就照样接受，复制到最后一份完整的为止。
- **选项都在打开之前检查**：哪种格式都没有的、这种格式没有的、写了两遍的、不能取这个值的，都是 `INPUT_OPTION`；当前这份 FFmpeg 没有的格式，或者不能从这种来源读的格式，是 `INPUT_FORMAT`。它们都是 `Other`，`message()` 会说出是哪个选项。
- **编了号的图片**从第一个号码读起，这个号码要在 `start_number` 和它后面的四个之内（范围由 `start_number_range` 定），一直读到缺了的那个号码为止：中间断了，就到此结束。清点时还在、轮到它时却没了的图片是错误。不支持 `glob`，也不能用文件日期当时间（`ts_from_file`）。
- **用 `Reader`、`Remuxer` 或 `Transcoder` 的 `open_url` 时**，每个选项只有一个位置：和数据有关的写进 `input`；和连接有关的写进 `network(options=..)`，也就是协议的选项、RTSP 的选项，以及怎么取播放列表（`http_persistent`、`allowed_extensions`）。写错了位置就是错误，会说出该写在哪里；下面列出的不允许的选项，写在那里同样不允许。`rtsp`、`rtp` 和 `sdp` 这几种格式由地址决定，不能写在 `input` 里。
- `keyframes`、`keyframe_before` 和 `read_subtitles` 不接受 `input`。

下面这些会被拒绝（`INPUT_REFUSED`，`message()` 会说明原因和该怎么做）。FFmpeg 5.1 到 9.1 里每一个解封装器的选项都在源码里读过；新出现的，或者某个构建自己加的，在有人看过之前一律拒绝。

| | |
| --- | --- |
| 会打开别的文件，或者规定哪些可以打开：`enable_drefs`、`use_absolute_path`、`safe`、`sub_name`、`assetmaps`、`seg_format_options`、`allowed_extensions`、`extension_picky` 等 | 把文件放到这种格式会去找的地方 |
| 会连接网络，或者规定怎么连接：`rtsp_transport`、`rtsp_flags`、`http_persistent`、`user_agent`、`timeout`、`listen_timeout`、`cert_file` 等，以及 `rtsp`、`rtp`、`sdp` 格式 | `Reader::open_url`、`Remuxer::open_url`、`Transcoder::open_url` |
| 由这个包决定的：`protocol_whitelist`、`format_whitelist`、`codec_whitelist`、`avioflags`、`seek2any` | |
| 设备、`lavfi`、`dvdvideo`、`vapoursynth`，以及其他自己打开输入的格式 | |

和 `ffmpeg` 命令比较过（7.1.6，两边用同样的库）：45 条带 `-c copy` 的命令，涉及八种像素格式、十种 PCM、5.1 声道、编了号的 PNG 和 JPEG，以及 MP4、Matroska、MPEG-TS、HLS 和拼接列表的选项。其中 42 条的数据包和时间逐字节相同。另外三条的差别来自 `remux` 的规则，和输入无关：两条的开头有显示在第一个关键帧之前的画面，这里不要它们；一条的第一个 AAC 数据包写明自己短一些。有两种命令能写，这里会拒绝：把 `mulaw`、`alaw` 或者 PNG 放进 Matroska（`COPY_CONTAINER`）。

### 切成小段的文件（HLS、DASH、`segment`、`image2`）

用 `Writer::open` 写，选项就是 FFmpeg 封装器的选项。[`examples/pieces`](examples/pieces) 里每一种都有，还能把编了号的图片做成视频：

```pion
let hls = ffmpeg::WriterConfig::{
  ..ffmpeg::writer_config(),
  format: "hls",
  options: [("hls_time", "6"), ("hls_playlist_type", "vod"), ("hls_segment_filename", "out/film%03d.ts")],
  video: Some(ffmpeg::VideoConfig::{ ..ffmpeg::video_config(1920, 1080, 25), options: [("g", "150")] }), // a keyframe for each piece
  audio: [ffmpeg::audio_config(48000, 2)],
}
let w = ffmpeg::Writer::open("out/film.m3u8", hls)?
```

- 文件夹要事先建好。每一段只能从关键帧开始，所以要给编码器写明关键帧间隔，或者写 `keyframes: Keyframes::Every(6_000_000L)`。`Every` 和 `hls_time` / `seg_duration` 对不上时，FFmpeg 封装器仍会等到不早于分段长度的下一个关键帧才切段：分段长度定下限，`Every` 决定能切在哪里。
- **每一段都算数**：有一段打不开、写不进去或者关不上（例如磁盘满了），下一次 `write_*` 或者 `finish` 就会报错。写完了却改不成正式名字的（`hls_flags=temp_file` 等会先写 `<名字>.tmp`）也一样，最迟由 `finish` 报告；播放列表每写一段都会再试一次。FFmpeg 自己的 `hls` 和 `dash` 会不作声地继续；写了它们的选项 `ignore_io_errors`，这里也一样。已经写好的段会留下。
- 用 MPEG-TS 分段时，请用 H.264、HEVC 或 MPEG-2。`mpeg4` 要加 `hls_segment_type=fmp4`：FFmpeg 不会把它的头信息写进 `.ts` 文件，什么播放器都放不了。
- 读播放列表时，如果缺了一段，FFmpeg 会跳过它继续，只在日志里写一行；一段都打不开才是错误。另外，它的 `dash` 读取器遇到带文件夹的相对路径时，找不到各段：请写完整路径。

### 图片形式的字幕（`SubtitleReader`）

蓝光（PGS）、DVD 和 DVB 电视里的字幕不是文字，而是一张张小图片，带着时间和位置。`SubtitleReader` 把它们一条一条读出来。很多播放器显示不了这种字幕，可以像下面这样先画到画面上：

```pion
let s = ffmpeg::SubtitleReader::open(ffmpeg::Source::File("film.mkv"))? // or a .sup, or the .idx of a DVD
let f = ffmpeg::Filter::open(
  "[in][sub]overlay=eof_action=pass:format=gbrp",
  [ffmpeg::video_input(1920, 1080, 24), ffmpeg::video_input(1920, 1080, 24, label="sub")],
)?
// Whenever `f.receive()` says `Needs(1)`:
match s.next()? {
  Some(sub) => {
    let _ = f.send_subtitle(sub, input=1)?
  }
  None => f.end(input=1)?
}
```

[`examples/burn`](examples/burn/src/main.pion) 是完整的程序，带声音，能处理 HDR，也能处理和影片尺寸不同的字幕：`pionc run examples/burn -- in.mkv film.sup out.mp4`。

- **得到什么**：`next` 给出从 `start_us` 到 `end_us` 显示的内容，可以同时有好几块图片。每块的 `rgba` 一行正好 `width * 4` 字节，颜色没有预先乘以透明度（alpha）。只有最后一条、而且后面没有东西让它消失时，`end_us` 才是 `None`。DVB 电视会写明一条字幕最多显示多久；FFmpeg 自己的编码器写的是 30 秒。
- **位置**按一张 `width` × `height` 的画面来算。这个尺寸写在字幕里，不一定和视频一样大。有些 DVD 字幕没写尺寸，就用同一个文件里视频的尺寸；连视频也没有，返回 `Other(NO_CANVAS)`。
- **选哪一条流**：不写 `stream` 时，选图片字幕里标为默认的那条；没有默认的，就选第一条。只有文字字幕时返回 `Other(NO_BITMAPS)`，完全没有字幕时返回 `NoStream`。
- **时间**和 `Reader` 读同一个文件时给出的画面时间一致。文件里只有字幕时，时间照文件里写的给出，所以 `.sup` 和 `.idx` 能对上它们原来的影片。
- **`seek`** 之后，`next` 先给出那一刻正在显示的字幕，开始时间是它真正的开始时间。为此会从 10 秒之前读起；如果从那里还看不出正在显示什么，就再往前退，每次退的距离加倍，最多退到文件开头。
- **文件有损坏时**返回 `InvalidData`，哪怕 FFmpeg 自己只写一行日志就继续。再调用 `next`，会从坏掉的地方后面接着读。坏掉之前正在显示的那一条不会丢：它要等到结束时间确定，所以排在错误后面给出。
- **HDR**：把影片 `StreamInfo` 里的 `transfer` 传进来，字幕的颜色就会从 BT.709 转到 BT.2020，并转成 PQ 或 HLG；白色按 BT.2408 定为 203 cd/m²。读影片时用 `Hdr::Keep` 和 `Rgba16`，并让 `overlay` 使用 `format=yuv444p10`，这样字幕以外的画面几乎不变，最多差 1024 级里的 1 级。FFmpeg 从 6.1 起才支持在那里用这个格式。更早的版本最好只能用 `yuv422p10`，整张画面上颜色分明的边缘最多会差 1024 级里的 9 级。
- **`eof_action=pass`** 让影片在自己的最后一张画面结束。不写的话，如果有字幕在影片结束之后才开始或消失，`overlay` 会把最后一张画面再重复一次。
- **和 `ffmpeg` 命令比较**：和 `ffmpeg -filter_complex overlay`（7.1）得到的画面相同，最多差 255 级里的 1 级，时间也相同。有三处例外：命令行会在第一张画面上漏掉从 0 秒开始的字幕；字幕正好在某张画面的时刻结束时，命令行可能让它在那张画面上多留一次；不写 `eof_action=pass` 时，命令行会在末尾多加一张画面。
- **速度**：其他流直接跳过，不解码。在一台繁忙的 8 核 x86_64 Linux 机器上，文件已经在内存里，打开一个 1 GB（400 秒）的 Matroska 文件最多用了 12 毫秒，读完里面全部 134 条字幕用了 0.8 到 1.0 秒：文件要从头到尾读一遍。
- **做不到的**：得不到文字，那需要另外的文字识别程序。蓝光有时要求只显示图片的一部分（很少见），FFmpeg 不会裁，所以会显示整张。一条 DVB 流里装着好几套字幕时，会一起给出，和 `ffmpeg` 一样。`.idx` 需要旁边有对应的 `.sub`，所以只能用 `File` 打开。`send_subtitle` 只去掉超出画面的部分；`ffmpeg` 会丢掉那一整块图片。

### 运行中改滤镜参数（`Filter::command`）

拖动滑块调亮度、角落里的时钟、有人说话时把音乐压低：`command` 直接改滤镜的一个参数，不用重新建滤镜图。

```pion
let f = ffmpeg::Filter::open(
  "eq=brightness=0,drawtext=fontfile=\{ffmpeg::filter_path(font)}:text=0\\:00:x=20:y=20",
  [ffmpeg::video_input(1280, 720, 30)],
  files=[font],
)?
// Whenever `f.receive()` says `Needs(_)`, so that it holds from the next picture on:
f.command("eq", "brightness", "0.2")?
f.command("drawtext", "text", "0:01")? // not escaped
```

- **从什么时候起生效**：调用之后，这个滤镜收到的每一帧。`receive` 会先把已经有的都给你，然后才说 `Needs`，所以在这时改，就从下一张送进去的画面开始。滤镜自己攒着帧、或者用了 `threads` 时，会错开攒着的那几帧。
- **改哪个滤镜**：滤镜图里只有一个时，写它的名字。有几个同名的，就在滤镜图里给它起个名字，`volume@music=0.5`，然后写 `"music"` 或 `"volume@music"`。没有这个名字，或者有好几个，是 `Other(COMMAND_TARGET)`。
- **值**和滤镜图里的写法一样，但不用转义。不能用的值是 `Other(COMMAND_VALUE)`，滤镜照原来的值继续。滤镜没有这个参数，是 `BadFilterOption`。
- **开和关**：`f.command("negate", "enable", "0")`，凡是 FFmpeg 给了 `enable` 的滤镜都行（关掉时跳过它）。
- **只能改下面列出的参数**，其他的会得到 `FilterRefused`。FFmpeg 本身允许改更多，但在 5.1 到 9.1 里，有一些会让进程直接退出，或者读到内存之外。画面尺寸不能改，因为后面的滤镜不会知道；要改尺寸，请新建一个 `Filter`。
- **`drawtext`**：`x`、`y`、`fontsize` 等数字在这里只能写数字，不能写 `w/2` 这样的算式，而且有范围：`fontsize` 1 到 1000，`borderw` 0 到 100，`alpha` 0 到 1，`x` 和 `y` 不超过 ±16384，阴影和 `line_spacing` 不超过 ±1000。9.1 之前的 FFmpeg 有些改动会漏掉几百字节内存，6.1 之前每次都漏：如果文字一秒变很多次、连续几个小时，用 `%{pts}` 之类的写法更好。
- **`atempo`** 最高只能改到 2；一开始就高于 2 的，不能再改。
- **`streamselect`、`astreamselect`**：只能在尺寸和格式都相同的几路输入之间切换。
- **`curves`**：可以改各个颜色的点，不能改 `preset` 或文件。
- **`gblur`**：`sigma` 和 `sigmaV` 相等时，改 `sigma` 会两个一起改，哪怕滤镜图里两个都写了。想让 `sigmaV` 保持原来的值，改完再设一次 `sigmaV`。
- **`crop`**：在 `nv12`、`yuv420p10` 等横向色度减半且每份色度占两字节以上的格式里开 `exact=1` 时，除非打开滤镜图时 `x` 就已经是奇数或随画面变化的表达式，否则运行中把 `x` 改成这类值会返回 `Other(COMMAND_VALUE)`。

<details>
<summary>可以改的参数</summary>

| 声音 | 参数 |
|---|---|
| `acompressor`、`sidechaincompress` | `level_in`、`threshold`、`ratio`、`attack`、`release`、`makeup`、`knee`、`mix` |
| `acrusher` | `level_in`、`level_out`、`bits`、`mix` |
| `aexciter` | `level_in`、`level_out`、`amount`、`drive`、`blend` |
| `afftdn` | `noise_reduction`、`noise_floor` |
| `agate`、`sidechaingate` | `level_in`、`range`、`ratio`、`makeup` |
| `alimiter` | `level_in`、`level_out`、`limit` |
| `allpass`、`bandpass`、`bandreject`、`highpass`、`lowpass` | `frequency`、`width`、`mix` |
| `amix` | `weights` |
| `asubboost` | `dry`、`wet`、`boost`、`decay`、`feedback`、`cutoff`、`slope` |
| `atempo` | `tempo` |
| `bass`、`equalizer`、`highshelf`、`lowshelf`、`tiltshelf`、`treble` | `frequency`、`width`、`gain`、`mix` |
| `crossfeed` | `strength`、`range`、`slope`、`level_in`、`level_out` |
| `crystalizer` | `i` |
| `dialoguenhance` | `original`、`enhance`、`voice` |
| `extrastereo` | `m` |
| `stereotools` | `level_in`、`level_out`、`balance_in`、`balance_out`、`slev`、`sbal`、`mlev`、`mpan`、`base` |
| `stereowiden` | `feedback`、`crossfeed`、`drymix` |
| `virtualbass` | `strength` |
| `volume` | `volume` |

| 画面 | 参数 |
|---|---|
| `backgroundkey` | `threshold`、`similarity`、`blend` |
| `blend` | `all_opacity`、`c0_opacity`、`c1_opacity`、`c2_opacity`、`c3_opacity` |
| `cas` | `strength` |
| `chromahold`、`chromakey`、`colorhold`、`colorkey` | `color`、`similarity`、`blend` |
| `chromashift` | `cbh`、`cbv`、`crh`、`crv` |
| `colorbalance` | `rs`、`gs`、`bs`、`rm`、`gm`、`bm`、`rh`、`gh`、`bh` |
| `colorchannelmixer` | `rr`、`rg`、`rb`、`ra`、`gr`、`gg`、`gb`、`ga`、`br`、`bg`、`bb`、`ba`、`ar`、`ag`、`ab`、`aa` |
| `colorcontrast` | `rc`、`gm`、`by`、`rcw`、`gmw`、`byw`、`pl` |
| `colorize` | `hue`、`saturation`、`lightness`、`mix` |
| `colorlevels` | `rimin`、`gimin`、`bimin`、`aimin`、`rimax`、`gimax`、`bimax`、`aimax`、`romin`、`gomin`、`bomin`、`aomin`、`romax`、`gomax`、`bomax`、`aomax` |
| `colortemperature` | `temperature`、`mix`、`pl` |
| `crop`、`overlay` | `x`、`y` |
| `curves` | `master`、`red`、`green`、`blue` |
| `despill` | `mix`、`expand`、`red`、`green`、`blue`、`brightness` |
| `drawbox`、`drawgrid` | `x`、`y`、`width`、`height`、`color`、`thickness` |
| `drawtext` | `text`、`x`、`y`、`alpha`、`fontsize`、`fontcolor`、`boxcolor`、`box`、`bordercolor`、`borderw`、`shadowcolor`、`shadowx`、`shadowy`、`line_spacing` |
| `eq` | `contrast`、`brightness`、`saturation`、`gamma`、`gamma_r`、`gamma_g`、`gamma_b`、`gamma_weight` |
| `exposure` | `exposure`、`black` |
| `gblur` | `sigma`、`sigmaV` |
| `hsvhold`、`hsvkey` | `hue`、`sat`、`val`、`similarity`、`blend` |
| `hue` | `h`、`s`、`H`、`b` |
| `huesaturation` | `hue`、`saturation`、`intensity`、`strength` |
| `lagfun` | `decay` |
| `lenscorrection` | `cx`、`cy`、`k1`、`k2` |
| `lumakey` | `threshold`、`tolerance`、`softness` |
| `monochrome` | `cb`、`cr`、`size`、`high` |
| `negate` | `negate_alpha` |
| `pixelize` | `width`、`height` |
| `rgbashift` | `rh`、`rv`、`gh`、`gv`、`bh`、`bv`、`ah`、`av` |
| `rotate` | `angle` |
| `scroll` | `horizontal`、`vertical` |
| `shear` | `shx`、`shy` |
| `streamselect`、`astreamselect` | `map` |
| `vibrance` | `intensity`、`rbal`、`gbal`、`bbal`、`rlum`、`glum`、`blum` |

同一个参数的别名也行，比如 `f` 就是 `frequency`。有哪些滤镜和参数，要看链接的是哪一版 FFmpeg。

</details>

### 隐藏字幕（`read_captions`）

北美的电视节目，以及为电视制作的影片，会把字幕藏在画面数据里（标准叫 CEA-608，放在 H.264、HEVC 或 MPEG-2 的数据包里），所以在流的列表里看不到。`read_captions` 把它读出来，得到的 `cues` 和 `read_subtitles` 给的一样（`channel` 说明它们来自哪个频道），可以写成任何一种字幕文件：

```pion
let found = ffmpeg::read_captions(ffmpeg::Source::File("show.ts"))? // the channel that says something first
let missing = found.damaged // look at this first: some of them may be missing
ffmpeg::write_subtitles("show.srt", found.cues)?
let spanish = ffmpeg::read_captions(ffmpeg::Source::File("show.ts"), channel=Some(3))? // CC3
```

- **频道**：`channel` 填 1 到 4，对应 CC1 到 CC4。多数影片只有 CC1；第二种语言常常放在 CC3。不写时，选最先出现文字的那个频道。其他频道的字幕、文字服务和节目信息都会去掉。
- **没有隐藏字幕时**返回 `Other(NO_CAPTIONS)`；别的频道有、只是你要的那个频道没有，也是它。不会给出空列表。如果只有新一代的 CEA-708，返回 `Other(CAPTIONS_708)`：FFmpeg 读不了这一种。多数带 CEA-708 的影片同时也带着老的 CEA-608，那就能读。
- **时间**和 `Reader` 读同一个文件时给出的画面时间一致。`ffmpeg` 命令从它能显示的第一张画面算起，所以如果录像是从中间开始的，命令给出的时间会整体早一点点。到片尾还没消失的字幕，在最后一张画面结束时结束；录像的时钟往回跳时还在显示的字幕，也在跳之前的最后一张画面结束时结束。
- **文件有损坏时**，跳过坏的地方，接着往后读。只有一条都没读出来、而且确实遇到了损坏，才返回 `InvalidData`。读完先看 `damaged`：跳过了坏的地方，或者文件没到结尾就断了，它就是 `true`。不过文件断了不一定认得出来：Matroska 和 MPEG-TS 断了，FFmpeg 不会说；MP4 正好断在两张画面之间时，也不会说。另外，如果只是画面数据里有些字节错了，外面的数据包都正常，也看不出来。
- **选哪一条流**：不写 `stream` 时，先选只装隐藏字幕的单独一条流（QuickTime 里的 `c608`）；没有这种流，或者它是空的，就选最合适的视频流。Scenarist 字幕文件（`.scc`）也算这种流。`read_subtitles` 读不了它们。如果这种流里两个场都有字幕，FFmpeg 6.1 会把第二场的当成第一场的。
- **和 `ffmpeg` 命令比较**：影片只有一个频道时，和 `ffmpeg -f lavfi -i "movie=show.ts[out+subcc]" -map 0:s out.srt`（7.1）得到的文字相同，时间相差不超过 1 毫秒，只有两处例外：一是上面说的开头；二是到片尾还没消失的字幕，命令会猜一个结束时间，滚动显示的则会直接漏掉。同一个场里有好几个频道时，命令会把它们混成一段文字。
- **速度**：H.264 和 HEVC 的画面不用解码。在一台繁忙的 8 核 x86_64 Linux 机器上，文件已经在内存里，读一部 1 GB 的影片（400 秒，1080p），MP4 用了 0.5 到 1.1 秒，MPEG-TS 用了 3.5 秒。其他编码、裸流（`.h264`）和 AVI 要解码画面，解码要多久，它就要多久。
- **做不到的**：这是一次调用，会把文件读到底，中途不能取消。位置和颜色，只保留 FFmpeg 写进 `styled` 的那些。

### 一边编码一边拿到数据（`Outlet`、`Writer::open_outlet`）

适合还在编码就开始播放的网页，或者程序自己管的任何连接。一个线程写，另一个线程把写出来的数据一块一块取走、发出去：

```pion
let outlet = ffmpeg::Outlet::new()?
// The encoder's thread, with `write_video`, `write_audio` and `finish` as for a file:
let w = ffmpeg::Writer::open_outlet(outlet, ffmpeg::WriterConfig::{ ..ffmpeg::writer_config(), format: "mp4", video, audio })?
// The other one:
match outlet.next()? {
  Piece(p) => send(p.data)
  Nothing => () // only with `timeout_ms`
  End => () // the film is whole
}
```

[`examples/live`](examples/live/src/main.pion) 是完整的程序：编码在单独的线程上进行，`aio` 把每一块发给浏览器（`pionc run examples/live -- film.mov`）。

- **封装格式**：`mpegts`、`flv`、`mp4`、`mov`、`matroska`、`webm`；其他格式返回 `BadArg`，需要回头改写文件的选项也是（`index_first`、`global_sidx`、`hybrid_fragmented`、`add_keyframe_index`、`cues_to_front`、`reserve_index_space`）。MP4 和 MOV 会切成片段：每个关键帧开始一段，没有画面时每秒一段。所以第二个关键帧出现之前什么都不会来：请把编码器的 `g` 设成一秒以内的画面数。用 `movflags`、`frag_duration` 和 `frag_size` 可以换别的切法。
- **中途加入的观众**：先给他所有的 `Header`，再从任意一个 `Start` 开始往后全部给他。MPEG-TS 没有 `Header`，因为它的信息表在每个 `Start` 前面都会再来一次。Matroska 和 WebM 里，最后一个关键帧往后的画面没有自己的 `Start`；FFmpeg 6.1 之前的版本，在这两种格式里一个 `Start` 都没有（它忘了标）：请改用 MP4 或 MPEG-TS。时间仍然是整部影片的时间，所以对这样的观众来说不是从 0 开始。
- **内存**：写入时如果已经有 `max_bytes`（默认 16 MiB）或更多数据没人取，这次调用会先等，等到少于这个数。所以积压的最多就是这么多，再加上一次调用产生的数据；很长的声音请分几次给。`timeout_ms`（默认 30 秒）内没有任何人来取，`Writer` 就以 `Other(OUTLET_FULL)` 失败。两个数都必须大于 0，否则是 `BadArg`。不能等的程序，例如画面来自直播，可以先问 `waiting`，积压多了就跳过一些画面。
- **读写都在一个线程**也可以：每次调用 `Writer` 之后，用 `next(timeout_ms=Some(0L))` 一直取到 `Nothing`。这样不管 `max_bytes` 是多少，它都不会等。
- **和 `aio` 一起用**：编码要放进 `io.blocking`，因为 `Writer` 是在 C 里等的，`aio` 没法趁这时换别的任务来跑。直接写在任务里，会挡住同一个线程上的其他任务，来取数据的那个也在内：`Auto` 选了 `Fibers` 时（Linux 和 macOS）每次挡 20 到 40 毫秒，写明 `Backend::Fibers` 和 `cores=1` 时一直挡到 `timeout_ms` 到期。
- **结束**：`finish` 只说明数据都已放进 `Outlet`，不说明已经被取走。只有 `End` 才表示影片完整。如果 `Writer` 失败了、没有 `finish` 就关闭，或者根本没能打开，`Outlet` 会在已经产生的数据之后以 `Other(OUTLET_BROKEN)` 结束。请让观众那边也知道，例子的做法是不发 HTTP 的最后一个分块。
- **任何一边都可以随时离开**：`Outlet::close` 会结束 `Writer` 的等待，也会结束另一个线程上正在等的 `next`（两边都得到 `Other(OUTLET_CLOSED)`；之后再调用 `next` 是 `BadHandle`）。`Writer::close` 也会结束 `next` 的等待（`Other(OUTLET_BROKEN)`）。一个 `Outlet` 只能给一个 `Writer` 用，而且只能用一次。
- MP4 配 AAC 时，第一张画面会多显示约 20 毫秒，也就是声音提前开始的那一点。复制时如果声音比画面晚开始（或者反过来），晚的那一路的第一个数据包会放在时间 0，后面的都在原来的时间。加上 `movflags=+delay_moov`，这两种情况都可以避免，这时文件头和第一个片段一起来。
- 封面只能放进 Matroska：对切成片段的 MP4，FFmpeg 会不作声地漏掉它，所以这里返回 `Other(COPY_CONTAINER)`。带字幕时，所有数据都会晚一秒左右；MP4 里除了字幕还有 AC-3、E-AC-3 或 TrueHD 声音时，第一条字幕之前什么都不会来。
- 标签、`dispositions` 和 `attachments` 和写文件时一样；附件在 `Header` 里，所以每个观众都会收到。
- **复制也可以这样**：文件用 `Remuxer::create_outlet`，网络地址用 `Remuxer::open_url` 加 `CopyTo::Outlet`。上面说的都适用，只是会等待、会被拒绝的调用是 `step`，在 `done` 之前 `close` 会让 `Outlet` 以错误结束。`step` 正在等服务器时，`Outlet::close` 也会让它马上结束，返回 `Other(OUTLET_CLOSED)`：观众走了，不会有线程一直占到 `timeout_ms`。复制时不能决定关键帧在哪里，所以 MP4 的片段有多长，由原片决定；加上 `options=[("movflags", "+frag_every_frame")]`，每张画面都会马上给出来。
- 浏览器里没有这个功能。

### 画面留在显存里（`surfaces`）

**`Surface` 用完一定要 `close`。** 它不会自己释放：漏掉一张 3840 x 2160 的，25 MB 显存（8 位的是 12 MB）就一直占到程序结束。`Reader::surfaces_held` 告诉你还有几张没关。

适合播放器，以及别的要把画面交给系统图层或显卡的程序：画面不用拷出来，也不用转成 RGBA。

```pion
let options = ffmpeg::ReadOptions::{ ..ffmpeg::read_options(), hardware: ffmpeg::Hardware::Auto, upright: true, surfaces: 4 }
let r = ffmpeg::Reader::open("film.mov", options)?
while let Some(decoded) = r.read_decoded()? {
  match decoded {
    Surface(s) => {
      // A native function of the program's own, which gives the `CVPixelBufferRef` to a layer
      s.with_pixel_buffer(fn(picture) { unsafe { show(picture.ptr(), s.rotation, s.mirrored) } })?
      s.close()?
    }
    Frame(Video(f)) => send(f.rgba) // Ready to be shown
    Frame(Audio(f)) => send(f.pcm)
  }
}
r.close()?
```

- **哪里能用**：macOS 和 iOS，走 VideoToolbox。iOS 上能编译，还没在真机上试过。其他系统上的画面、FFmpeg 自己解码的画面，还有流里写明要裁掉左边或上边的影片，给的都是 `Frame`，也就是 `read_frame` 那样的 RGBA。影片中途也可能从一种变成另一种，比如硬件出了错，所以两种都要处理。给的是哪一种，只看 `read_decoded`，别看 `Reader::uses_hardware`：Mac 上的虚拟机里解 HEVC 的是苹果的软件，给的也是 `Surface`。
- **怎么摆正**：`Surface` 是影片里存的样子，手机拍的往往是躺着存的。显示时，`mirrored` 为真就先左右翻转，再顺时针转 `rotation` 度，缩放到 `shown_width` x `shown_height`（像素不是正方形的影片，比例也就对了）。这些交给图层或着色器做，几乎不花时间。`upright` 和 `hdr` 只管 RGBA：打开 `upright`，`Frame` 拿到就能显示，只剩 `Surface` 要自己转。
- **颜色**就写在这个对象上，系统会去那里找（`kCVImageBufferTransferFunctionKey` 等，HDR 还写明画面有多亮），只有容器写了颜色的影片也一样；其中 HEVC 要 FFmpeg 8.1 或更新的版本，自带的就是。哪里都没写的按 BT.709，矩阵和转 RGBA 时用的一样。
- **名额**：同时最多拿着 `surfaces` 张，这个数最大是 64。从 `read_decoded` 给出来到 `close`，每张都占一个，不管还有谁在用。拿满了，`read_decoded` 返回 `Other(SURFACES_HELD)`，不会悄悄换成 RGBA：关掉一张再调一次，什么都不会丢。排在这张画面后面的声音也要跟着等，所以请比「正在显示的加上备好的」多留一两张。
- **截图**：`Surface::rgba()` 把手上这一张转成 RGBA，和 `read_frame` 给的一样，也按 `upright` 和 `hdr` 来。暂停时截图，或者碰到没法直接显示的地方，就用它。
- **线程**：哪个线程都可以用它、关它。这时 `Reader` 可以接着读、`seek` 或者关掉，手上的画面都不会变。
- **系统对象**（`PixelBuffer::ptr`，也就是 `CVPixelBufferRef`）只借给 `with_pixel_buffer` 的这一次调用，之后就是空指针。原生代码要留得更久，就自己 `CVPixelBufferRetain`，`CALayer` 对 `contents` 就是这样做的。在它释放之前画面都不会变，`close` 之后也是，只是不再占名额。绝不要往里写：解码器可能还要用它。
- `width`、`height` 和 `Rgba16` 只对 RGBA 有意义，和 `surfaces` 一起写是 `BadArg`；写了 `surfaces` 却没写 `Hardware::Auto` 也是。在这样的 `Reader` 上，`read_frame` 照旧给 RGBA。
- 浏览器里没有这个功能。

## 数据包和帧

`PacketReader` 和 `FrameReader` 按恒定内存一次只读出一个数据包或一帧的元信息（不复制 RGBA 或 PCM 像素/采样缓冲），任意长度的文件都能读。`StreamInfo` 还带有 `profile`（未设置时为空）、`level`（未设置时为 `None`，绝不是 `-99`）以及 `color_primaries` / `color_transfer` / `color_space` / `color_range`（未指明时为空）；`MediaInfo.programs` 列出 MPEG-TS 的节目和它们包含的流。

```pion
let pr = ffmpeg::PacketReader::open(ffmpeg::Source::File("in.mp4"), stream=Some(0), start_us=Some(1000000L), end_us=Some(5000000L))?
while true {
  match pr.next()? {
    Some(pkt) => { let _ = (pkt.pts_us, pkt.dts_us, pkt.size, pkt.keyframe, pkt.discard) }
    None => break
  }
}
pr.close()?

let fr = ffmpeg::FrameReader::open(ffmpeg::Source::File("in.mp4"), stream=Some(0), start_us=Some(1000000L), end_us=Some(5000000L), threads=0)?
while true {
  match fr.next()? {
    Some(frm) => { let _ = (frm.best_effort_pts_us, frm.pict_type, frm.format, frm.light, frm.interlaced, frm.top_field_first) }
    None => break
  }
}
fr.close()?
```

- **数据包原始字节和编码头**：给 `PacketReader::open` 传 `data=true`，就能在 `PacketInfo.data` 里拿到每个数据包压缩字节的独立拷贝，在 `PacketInfo.side_data` 里拿到数据包附加数据（两者和元信息在同一把句柄锁里一次取出，多线程同时读也不会串包；拿到的 `Bytes` 在继续读下一个包或 `close` 之后依然有效）。`PacketReader::codec_data(stream)` 单独返回每条流的编码头数据（如 `avcC`、`hvcC`、AAC 的 `AudioSpecificConfig`），不会把大字体附件塞进 `StreamInfo`。配合这两项就能自己写封装，或者拆出 Annex B 格式的 H.264/HEVC 裸流。
- **逐帧 HDR 亮度和附加数据**：`FrameInfo.light` 给出解析好的逐帧 `Light`（`ContentLightLevel` 和 `MasteringDisplayMetadata`）。给 `FrameReader::open` 传 `side_data=true` 还能拿到原始的 `(名称, 字节)` 列表，名称来自 `av_frame_side_data_name`（数据包上是 `av_packet_side_data_name`）。字节流形式的附加数据（如 `ATSC A53 Part 4 Closed Captions`、`H.26[45] User Data Unregistered SEI message`、`ICC profile`）可以直接解析；结构化的条目（如 `Mastering display metadata`、`Content light level metadata`、`Motion vectors`、`AVDynamicHDRPlus`）是 FFmpeg 的 C 结构体原始字节，布局随架构和 FFmpeg 版本变化——已有结构化字段时请优先用 `FrameInfo.light`。
- **时钟和错误**：两个读取器都提供 `clock_us()`（原点和 `Reader::clock_us` 相同，所以 `pts_us + clock_us()` 对得上 `ffprobe` 的 `pts_time`）和 `packets_read()`。多线程解码（`threads != 1`）时，`FrameReader::packets_read()` 是近似值，因为解码器可能已经多读了几个包，而且流中间的画面损坏可能会以 `FrameInfo.corrupt = true` 的形式返回而不是直接报错（需要严格报错时请检查 `FrameInfo.corrupt` 或传 `threads=1`；注意 H.264 首帧部分损坏时，即使 `threads=1` 也可能标 `corrupt = true` 返回，FFmpeg 5.1 多线程解码时甚至可能不标 `corrupt`）。如果流在结尾遇到解码错误或截断错误，出错之前已经解出的帧会先正常返回，随后再返回错误。
- **截断检测**：截断的 MP4/MOV/M4A（包括 `faststart` 文件在 `mdat` 中间被截断，无论有没有设时间范围）、能从索引或容器元数据看出截断的分片 MP4/FLV，以及写了 `Segment` 长度但被截断的 Matroska/WebM，读到末尾时会返回 `INPUT_CUT`（`FfmpegError::Other(INPUT_CUT)`）而不是静默当成正常结束。没有总长度的流式格式——MPEG-TS、MP3、ADTS AAC、FLAC、OGG、WAV、裸码流，以及 `Segment` 长度未知的边录边写 Matroska——仅靠 `PacketReader` 无法和正常的短文件区分（不过 WAV 会给残缺的最后一包标上 `corrupt=true`，`FrameReader` 也会在解码时抓到截断的码流）。
- **`start_us`**：`PacketReader` 跳到 `start_us` 之前最近的关键帧，从这个关键帧开始返回数据包（方便直接送去解码；读全部流且音频早于首个视频关键帧开始时，该关键帧之前的音频会被跳过，行为与 `ffmpeg -ss` 一致；有些影片，包括很多 WMV，在那之前放着好几秒属于后面画面的声音，用 `stream=Some(..)` 单独读声音就不会少）。`FrameReader` 从同一个关键帧开始解码（忽略开放 GOP 开头解不出来的领先帧；对于帧内刷新流，从文件中途开始时恢复完成之前的帧不可用），但只返回 `start_us` 及以后的帧；声音在文件里比这个关键帧靠前的（不读画面时，比别的声音靠前的），最多 10 秒，也会返回。没有时间戳的流（例如裸 H.264）指定 `start_us` 或 `end_us` 时返回 `BadArg`。和 `ffprobe -read_intervals` 可能从 GOP 中间开始或在第一条超界的包就停不同，这里两个读取器都从可解码的关键帧起步，并按每条流的 DTS 判断 `end_us`。
- **`end_us`**：每条流各自按 `dts_us >= end_us` 判断是否读完，这样不会漏掉排在高 PTS 参考帧后面的 B 帧，也不会漏掉交错离得很远的其他轨道。一条流过了 `end_us` 之后就跳过它后面的包；所有流都过线后停止。对于很稀疏的流（例如字幕，包括用 `stream=Some(..)` 只选字幕轨时），只要有别的流超过 `end_us` 达 10 秒（`INSPECT_SPARSE_SLACK_US`）也会停止。
- **无时间戳的包及与 `ffprobe` 的差异**：AVI 不说明画面什么时候显示。其中带 B 帧的 H.264 和 HEVC，0.41.2 起每个包都有 `pts_us`，就是 `Reader` 显示这张画面的时间，而 `ffprobe` 里没有。这样的 H.264 如果是隔行的、每个场各占一块，0.41.2 起同一张画面的两个场在这里是一个包，在 `ffprobe` 里是两个。在有时间戳的流上指定时间范围时，偶尔出现既没有 PTS 也没有 DTS 的包，会沿用同一条流上一个有时间戳的包的保留状态。内嵌封面（`attached_pic`）会被 `FrameReader` 跳过；容器里没有写时长的音频帧，会按 `samples / sample_rate` 算出时长。FLV 或 MPEG-TS 里半路冒出来的新流会动态跟踪。

## 安全

- 句柄（指向底层对象的编号）是私有的，每个只用一次：关掉之后，旧的不会碰巧指到后来的新对象。关闭时会先等进行中的调用结束；`close` 之后，任何线程上的调用都返回 `BadHandle`。同一个句柄上的调用一个接一个执行，不同句柄可以同时运行。
- 路径永远只当作本地文件，不会当成网址；写文件时也一样，包括那种封装格式自己另外打开的所有文件。如果一个文件里提到其他文件（播放列表），也只能碰到本地文件；从字节打开的什么都碰不到。FFmpeg 只在 `Reader::open_url`、`Writer::open_url`、`Remuxer::open_url` 和 `Transcoder::open_url` 里连接网络。
- **`open_url` 的名单只管用什么协议，不管连的是谁**：陌生人给的地址，或者它背后的播放列表，仍然可能指向你内网里的机器。这种地址请用 `Feed` 或 `ffmpeg_stream`，照 `examples/remote` 和 `examples/play` 的做法来连。系统查询域名的过程无法打断：`timeout_ms`、`Cancel` 和 `close` 要等查完才起作用。
- 默认会检查服务器的证书，也检查证书是不是发给这台服务器的。8.0 之前、用 OpenSSL 构建的 FFmpeg 做不到；对 `rtsps`，8.0 之前的所有版本都做不到。这时 `open_url` 以 `NET_UNVERIFIED` 失败：意思是这份 FFmpeg 没法检查，不是说服务器有问题。写上 `options=[("tls_verify", "0")]` 仍然能连，但**这样就不知道对方到底是谁**。用 mbedTLS 构建的 FFmpeg，需要用 `("ca_file", path)` 指定一份可信证书机构的文件。
- FFmpeg 8.0 之前，要从一个地址打开 DASH 清单，`protocols=["file", "http", "https", "tls", "tcp"]` 必须写全，还要写 `("tls_verify", "0")`，否则返回 `NET_UNGUARDED`：对于清单里写的地址，那些版本不会遵守比这更严的限制。`ffmpeg_stream` 没有这个问题。
- FFmpeg 8.0 之前的版本，完全不打开 DASH 清单（`.mpd`）（`DASH_REFUSED`）：其中有些版本会去连接清单里写的任何地址。请用 [`ffmpeg_stream`](../ffmpeg_stream/README.zh.md) 播放。这个包 0.11.0 之前的版本会打开它们；所以配上 FFmpeg 5.1.0 到 5.1.6、6.0.0 到 6.0.1、6.1.0 到 6.1.2、7.0.0 到 7.0.2 和 7.1.0 时，陌生人给的文件能让程序去连接任意地址，包括内网里的。Ubuntu 24.04 带的就是其中之一（6.1.1）。浏览器版本不受影响。
- AviSynth 脚本（`.avs`）一律不打开（`SCRIPT_REFUSED`）：FFmpeg 会执行它们，而脚本能加载程序库。只有带 AviSynth 构建的 FFmpeg 才认识这种文件，很多现成的 Windows 版本就是；这个包 0.11.0 之前没有拦住它们。
- 滤镜图只能读调用者在 `Filter::open(.., files=[..])` 里列出的文件，不列就一个都不能读。只允许已知的滤镜，不管用什么写法；每一个都在它的代码运行之前检查。其余的都是 `FilterRefused`：

  | 滤镜图里写了什么 | |
  | --- | --- |
  | `lut3d`、`lut1d`、`subtitles`、`ass`、`movie`、`amovie`、`arnndn`；`drawtext` 的 `fontfile` 和 `textfile`，`curves` 和 `selectivecolor` 的 `psfile`，等等 | 只能是列出的文件。比较之前会先把相对路径、`.`、`..` 和链接解析掉，FFmpeg 拿到的是列表里那个文件的绝对路径，不是滤镜图里写的 |
  | `subtitles` 和 `ass` 的 `fontsdir` | 同上，但列出的是文件夹。里面的每个文件都会读 |
  | 给 `movie` 或 `subtitles` 的文件又引用别的文件（HLS、DASH、拼接列表、图片序列）；网址；`movie` 的 `format_name` 和 `format_opts` | 绝不允许 |
  | 写明要写入某个文件的选项：`psnr` 的 `stats_file`、`metadata` 的 `file`、`curves` 的 `plot` 等 | 绝不允许 |
  | `sendcmd`、`zmq`，它们会在运行中改动其他滤镜 | 绝不允许 |
  | `frei0r`、`ladspa`、`lv2`，它们会加载代码 | 绝不允许 |
  | 需要设备或屏幕的（`*_vulkan`、`*_cuda`、`ddagrab` 等） | 绝不允许 |
  | 按名字指定编码器，因为它可能属于某个设备：`uspp` 的 `codec` | 绝不允许 |
  | `realtime`、`arealtime`、`cue`、`acue`，它们会一直睡到某个时刻 | 绝不允许 |
  | 其他会打开文件的滤镜：`sofalizer`、`removelogo`、`libvmaf`、`vidstab*`、`dnn_*` 等 | 绝不允许 |

  列出的路径必须是普通文件，`fontsdir` 则是文件夹：管道或设备可能让它永远卡住，所以 `open` 会拒绝（`BadArg`）。滤镜使用期间，不能让你不信任的人有机会修改或替换列出的文件：有些文件是先检查，之后再由 FFmpeg 重新打开的。

  `arnndn` 的模型文件会先完整读一遍再交给 FFmpeg，因为 9.1 之前的版本在模型各层对不上时，会读到数组外面去；这种文件返回 `InvalidData`。
- 滤镜图不能有环，也就是数据又回到它经过的滤镜（`BadGraph`）：比如遇到 `amix` 和 `acrossfade`，FFmpeg 会卡死或耗尽内存。所以必须有环才能用的 `feedback` 不能用。最多 1024 个滤镜（`Limit`）。
- 滤镜图仍然可以占用任意多的时间和内存。可以把陌生人给的数字放进去，绝不要把他们给的文字放进去。
- 超过 2^28 个像素，或者单边超过 65,535 的画面会被拒绝（`Limit`）。
- 在 x86-64 上，`gblur` 对单步整数格式的小画面会自动绕开画对，只有在多步（`steps > 1`）、浮点格式，或所用 FFmpeg 缺少 `tile`/`fillborders` 时才拒绝（`Limit`）；68x8 起的画面都没问题。
- FFmpeg 5.1 到 9.1 里，接在 `vflip` 或 `vectorscope` 旁的滤镜、浮点格式下接在 `crop` 或 `untile` 后的 `lut3d`/`haldclut`、色度减半或打包格式里奇数尺寸的 `vstack`/`hstack`/`xstack`/`framepack=lines`/`colormatrix`/`tinterlace`/`kerndeint` 与 `waveform`（`lowpass`）、奇数 `x` 的 `crop=exact=1`、以及 `ya8`/`ya16` 上取透明通道的 `alphaextract`/`extractplanes`，凡是能画对的都会自动绕开；所用 FFmpeg 缺少所需辅助滤镜时会拒绝并写明怎么改。
- 无法绕开的滤镜图会被拒绝，`message()` 会写明该怎么改：

  | 滤镜 | 会拒绝的写法 | 换成什么 |
  | --- | --- | --- |
  | `crop` | `nv12`/`yuv420p10` 下 `exact=1` 的 `x` 为奇数或变化表达式，且任一表达式用到 `hsub`/`vsub`（`BadGraph`） | 前面加 `format=yuv444p`（或 `yuv444p10`），并改写具体数值替代 `hsub`/`vsub` |
  | `framepack` | 画面带透明，`frameseq` 和 `columns` 除外（`BadGraph`） | 每路输入前加 `format=yuv420p` 或 `format=gbrp` |
  | `kerndeint` | 颜色平面不足 4 行（`Limit`） | `yuv420p` 至少 7 行，或更大 |
  | `waveform` | `lowpass` 且 `display=parade` 显示多个分量时，色度减半的宽或高为奇数（`BadGraph`） | 按 `message()` 提示加 `scale=W:H` |
  | `minterpolate` | `mc_mode=aobmc`，而宽或高不是块大小（16）的倍数，比如 1920x1080；FFmpeg 5.1.11、6.1.7、7.1.6、8.0.4、8.1.4、9.0.3 起不受影响（`BadGraph`） | `mc_mode=obmc`，或者 `me_mode=bidir` |
  | `ahistogram` | `hmode=sign` 而宽是偶数（默认尺寸就是），`ascale=lin` 除外；`dmode=separate` 而 `rheight=1`，或者只有一行（`BadGraph`） | `size=1281x720,scale=1280:720`；`rheight=0.9` |
  | `datascope` | `axis=1`，而画面放不下那些数字（`Limit`） | `message()` 里给出的尺寸 |
  | `avsynctest` | 小于 2x17，或者一秒不到一张画面（`Limit`） | `size=2x17`、`framerate=1` 或更大 |
- 输入的选项（`input`）离不开给出的那份数据：会打开别的文件、连接网络或者去掉这里某项检查的，都会被拒绝。不过它们仍然可以占用时间和内存（`probesize`、`loop`），所以可以把陌生人给的数字放进去，绝不要把他们给的文字放进去。
- `WriterConfig.options`、`format` 和编码器的选项只能由程序自己写：绝不要把陌生人写的内容放进去。其中有些会让它再写出其他文件（`hls`、`segment`、`tee`）。
- 只有 `Surface::with_pixel_buffer` 会把指针交给程序。原生代码拿它做了什么，这个包检查不了：只在这一次调用里用，要留就先 retain，绝不要往里写。
- 别人给的文件，FFmpeg 就在你的程序进程里解码。请及时更新你用的那份 FFmpeg。

## 行为变化

为旧版本写的程序可能会注意到的变化，以及该怎么办。

| 版本 | 以前 | 现在 | 要改什么 |
| --- | --- | --- | --- |
| 0.41.8 | 打开部分高码率 MPEG-TS 录像时会带探测上限重开并再次探测流以确认结尾；浏览器端探测会软解 H.264/HEVC 帧，导出也会重新规划直拷 | 首次探测已认全音视频流时会先尝试直接扫尾，必须重开时可跳过已知视频流的重复解码；浏览器端在 H.264/HEVC 头信息足够时可省去软解探测，导出可复用符合条件的匹配直拷方案 | 不用改 |
| 0.41.7 | 高码率 MPEG-TS 文件的第一包声音如果在 5 MB 之后（80 Mbit/s 时约半秒），打开后没有声音，也不报错；最后几幅画面如果从末尾 250 KB 之前就开始，时长会在它们之前结束，按时长剪出来就少了这几幅 | 在前 64 MiB 且前 7 秒之内开始的声音都能找到，末尾在大约最后一秒（4～32 MiB）之内找。用系统的 FFmpeg 且低于 7.1 时，时长仍可能在最后几幅之前结束 | 不用改。自己设了 `probesize` 或 `duration_probesize` 的，仍按所设的来 |
| 0.41.6 | 由几段拼成的 H.264 或 HEVC AVI，只要读到过后面 B 帧重排更深的一段，再往回跳时前面的画面就会晚一帧或几帧，跳转也会落到错误的画面上 | 往回跳得到的画面和时间与从头顺读一致 | 不用改 |
| 0.41.6 | 0.41.5 里，没有文字字幕的 AVI 跳回开头时，如果索引损坏、缺了图片字幕（XSUB）的条目，这些字幕就会丢。从服务器打开带文字字幕的 AVI 时，每条文字字幕最多要多下载 5 MB。有文字字幕的时钟晚于影片开头时，可能有一条文字字幕读不出来，或者有一幅画面、一段声音不对。调色板后面有不止一个 `BottomUp` 标记的无压缩 8 位 AVI 在跳转后颜色不对 | 图片字幕和 0.41.4 一样都在；打开时只下载需要的部分；所有画面、声音、字幕和颜色都正确 | 不用改 |
| 0.41.6 | MP4 或 MOV 的某段编辑停在 B 帧中间、声音又比画面长很多时，`Remuxer` 和 `Transcoder` 复制出来的文件会把最后几张画面排在晚了几秒的声音后面（0.41.5 起），边下载边放的播放器要先读完这几秒 | 最后几张画面和同一时刻的声音排在一起；后面还接着片段时，以及 `Remuxer` 输出 MP4、MOV 以外的容器时除外 | 不用改 |
| 0.41.6 | 复制 H.264 或 HEVC 视频进 MP4 或 MOV 时，中途分辨率变化后 FFmpeg 仍只写一条 `stsd` 描述项（或在附加 `extract_extradata` 时把所有描述项的宽高都写成第一段的），导致苹果播放器在尺寸变化处报错停播，或把后续画面裁切、拉伸成第一段的尺寸 | 在 FFmpeg 8.0 及以上版本中，`Remuxer` 与 `Transcoder` 流复制写入非分片 MP4 和 MOV 时，会在 H.264 或 HEVC 中途分辨率变化处自动写出带各自正确宽高的新 `stsd` 描述项（来源未声明像素宽高比时补写 `pasp` 1:1 以免 FFmpeg 系播放器拉伸画面，并沿用来源的 NAL 长度前缀字节数），同时保留包内参数集。注：即使各描述项均含 `pasp`，GStreamer 播放多 `stsd` MP4/MOV 时对尺寸变化后片段仍会算出拉伸的像素宽高比 | 不用改 |
| 0.41.5 | 在默认流晚起或首帧非关键帧的 AVI 上，仅读音频打开的 `Reader` 跳转到 `0` 或默认流首包之前时会直接报错 | 跳转到 `0` 或默认流首包之前时会正常回退到最早所选音轨的首块，解码结果与顺读一致 | 不用改 |
| 0.41.5 | 里面带文字字幕的 AVI（SRT 或 ASS 单独占一条流，比如 AVI-Mux GUI 写出来的），无论怎么读，开头都是错的：某一条流会丢一块，另一块顶了它的位置。于是画面一直错到下一个关键帧，往往有好几秒；或者少一小段声音、少一条图形字幕（XSUB），图形字幕每次 `seek` 回开头还会再丢一次。FFmpeg 自己的程序也这样。256 色以内的原始画面存成的 AVI，如果没读过就先 `seek`，之后所有画面都是同一种颜色，从中间截取的片段也一样 | 不管文字放在文件哪里，`Reader`、`FrameReader`、`PacketReader`、`Remuxer`、`Transcoder` 和字幕读到的都和文件里的一致。`seek` 之后颜色也对 | 不用改。以前用这种文件的开头做出来的东西要重新做 |
| 0.41.5 | MP4 或 MOV 的某段编辑停在 B 帧中间、且由 `Remuxer` 或 `Transcoder` 复制的片段里不再有这条视频的画面时，最后几张 B 帧解码要用的隐藏参考画面会排在它们后面露出来，一直停到下一个片段或文件结束 | 输出到 MP4 或 MOV 且后面不再接其他片段时会把这张参考画面藏住；输出到其他容器或后面还有片段时只在片段末尾显示最后一格 | 不用改 |
| 0.41.5 | 用 `Remuxer` 只复制声音时，如果数据包的时间写进新文件要取整（例如把 Opus 放进 Matroska，或者把 MPEG-TS 里的声音放进 MP4 或 Matroska），一个片段可能比要求的结束时间多出最多 10 秒，也不报错 | 片段到要求的结束时间正在播放的那个数据包为止 | 不用改 |
| 0.41.4 | Matroska 文件里，如果编码器会先攒一批画面再编（x264、SVT-AV1），每秒只有一张画面或更少的流，画面会排在同一时刻的声音后面，最多差一分钟。用 `Remuxer` 或 `Transcoder` 复制时，这些画面或片段的声音可能丢掉而不报错，也可能报 `InvalidData`；H.264 带 B 帧时，用 `Transcoder` 复制，画面的时间还可能是错的。这样的流比声音早几毫秒开始时，从头复制，第一张画面不显示，后面的全都提前 | 会一直读到每条流都给出片段里的全部内容为止，所以从这种影片里剪很短的一段，可能比以前慢。时间和原片一致，第一张画面从开头就显示 | 不用改 |
| 0.41.4 | 片段里的画面由 MP4 或 MOV 靠后的一段编辑显示时，用 `Transcoder` 复制，画面可能全部丢掉而不报错，也可能报 `COPY_EDITS`；用 `Remuxer` 拼接时也可能这样报错。片段中间靠后的一段编辑，画面也可能缺了而不报错。第一条视频流在片段里没有画面时，`Transcoder` 的进度是 0/0 | 这些都能复制了；复制后会露出原片藏着的画面时，报 `COPY_EDITS`。进度改按片段里有内容的流来算。`Transcoder` 复制的片段里既没有画面也没有声音时，报 `COPY_EMPTY` | 不用改 |
| 0.41.4 | `Transcoder` 里用 `"copy"` 和 `hide_before_start` 时，片段开头那一刻停着的画面如果更早就出现了，就不显示，后面的画面全都提前，提前的时间就是它还要停的时间：幻灯片会差几秒，后面没有别的画面时什么都看不到。用 `Remuxer` 拼接时，如果一个片段停在一张幻灯片中间，要等这张放完才接下一个片段，中间没有声音 | 那张画面从片段开头就显示，其余画面都在自己的时间上。后面还有片段时，幻灯片随它的片段一起结束 | 不用改 |
| 0.41.4 | 影片有几条视频流时，用 `Remuxer` 或 `Transcoder` 复制，其中一条在片段里的画面可能全部丢掉，也不报错，多半是因为它的上一个关键帧在片段之前。用 `hide_before_start` 时，这样的流会晚出现，要等到它的下一个关键帧，或者根本不出现 | 用 `hide_before_start` 时，它从片段开头就有画面：所需的关键帧会一起放进文件，和第一条流的一样藏着，除非编辑列表在这个关键帧后面还藏着画面。其他剪法里，它从第一条流开始的地方起、自己的第一个关键帧开始；那一刻还停着的关键帧（比如幻灯片）也算。某条流（只有一条时也一样）在片段里有画面、却没有关键帧时，`step` 或 `run` 报 `COPY_NO_KEYFRAME`，不留下文件 | 报 `COPY_NO_KEYFRAME` 时，用 `hide_before_start`（限 MP4 或 MOV 的第一个片段），换一个开头或结尾，不要这条流（`Streams::Only`），或者重新编码它 |
| 0.41.3 | 带起始码的 HEVC，开头的参数集坏了的（比如录像一开始就有损坏）：用 `Remuxer` 或 `Transcoder` 的 `copy` 直拷进 MP4、MOV、Matroska 或 FLV，FFmpeg 可能几个小时都不返回；拷进 MP4、MOV 或 FLV，也可能报成功，得到的文件却放不出来。用了 `extract_extradata` 过滤器的话，后面才坏的参数集也会让它几个小时不返回 | 马上拒绝，报 `InvalidData`，并说明原因。后面才坏的不拒绝，和 FFmpeg 7.1 一样留在画面里：FFmpeg 继续用前一份，苹果的播放器则会跳过一段，直到下一个参数集完好的关键帧。过滤器给它的那份描述不写进文件 | 不用改。这种片子请重新编码，或者拷进 MPEG-TS |
| 0.41.3 | 带起始码的 HEVC（MPEG-TS 里就是这样）用 `Remuxer` 或 `Transcoder` 的 `copy` 直拷进 MP4 或 MOV，中途换过编码设置的话（比如两段录像接成了一个文件），换过之后的画面不是坏的就是没了：FFmpeg 8.0 起（随包的就是）会把新的参数集（VPS、SPS、PPS）删掉 | 参数集留在画面里，和 FFmpeg 7.1 一样，每张画面都对。另带透明层或第二视角的片子照旧，没有改。苹果的播放器在换设置的地方仍可能停住：画面尺寸变了会停，H.264 也一样；HEVC 还有位深变了、编码块的大小变了、级别（level）变高了也会停。给这种 HEVC 加上 `extract_extradata` 过滤器的话，新的参数集和以前一样在文件里另有一份描述，苹果的播放器就能接着放，只是尺寸不同的画面会按第一段的尺寸裁切 | 不用改。以前拷过的这种片子要从原片重新拷：删掉的东西旧文件里已经没有了 |
| 0.41.3 | 带透明层的片子（HEVC with alpha，苹果的程序存进 MOV 的那种）用 `Remuxer` 或 `Transcoder` 的 `copy` 直拷，在 FFmpeg 7.1 及以后会丢掉透明层的参数集：拷进 MP4、MOV 时丢的只有 8 位的片子，拷进 Matroska 时 8 位、10 位都丢。这样的 MP4、MOV 苹果的播放器一张画面也不显示，连不透明的也没有。10 位的片子在 MP4、MOV 里把这些参数集另放一个盒子（`lhvC`），FFmpeg 7.1 及以后会照样拷过去，所以那些拷贝本来就是好的 | FFmpeg 8.0 及以后（随包的就是）参数集留在文件头里，拷贝能放，透明也在 | 不用改。丢了参数集的拷贝要从原片重新拷 |
| 0.41.2 | `Remuxer` 和 `Transcoder` 不肯从 AVI 里直拷带 B 帧的 H.264 或 HEVC（报 `COPY_NO_TIMES`），`PacketReader` 给出的这些包没有 `pts_us` | 每个包都说明它的画面什么时候显示，和 `Reader` 给的时间一样，可以像别的包一样直拷、剪和拼。隔行的 H.264 如果每个场各占一块，同一张画面的两个场合成一个包给出 | 不用改。还有两种包没有 `pts_us`：B 帧在 FFmpeg 打开文件时读到的那一段之后才出现；码流不靠关键帧就重新给画面计数，到下一个关键帧为止 |
| 0.41.2 | AVI 带 B 帧、声音又不比画面长时，最后几张画面（MPEG-4 和 MPEG-2 是一张，H.264 和 HEVC 是一张或几张）在 `Reader::info` 给出的结尾之后才显示。播放或剪到那里就会少掉它们，`seek_keyframe_after` 找不到其中的关键帧，`Remuxer` 从这几张画面开始的片段报 `COPY_EMPTY` | `duration_us` 算到最后一张画面显示完 | 不用改 |
| 0.41.2 | AVI 里的图片字幕（XSUB）出得晚，前面的字幕越多晚得越多；`seek` 之后时间不对，或者不再出来 | 不管从哪里开始读，都按字幕自己写的时间出来 | 不用改 |
| 0.41.1 | AVI 用空块让一张画面多停一会儿时，跳转后读出的时间可能偏晚：`PacketReader` 的包、`FrameReader` 的画面、`Reader` 里第二条视频流的画面都会这样。所以 `Transcoder` 剪出来的片子可能早一张开头或早一张结束，`Remuxer`、`Transcoder` 的直拷可能有空隙、声画错开或停在别的画面 | 这些时间都和从头读时一样，剪出来的就是要的那几张 | 不用改 |
| 0.41.1 | AVI 里的 H.264 或 HEVC 带 B 帧时，跳到关键帧前的最后几张画面，得到的画面会晚一两张，从那里剪的片子开头就少一两张 | `Reader`、`FrameReader` 和 `Transcoder` 会退到这张画面所需的关键帧，给出的就是要的那张 | 不用改 |
| 0.41.1 | 用 `Remuxer` 拼接时，后面的某个片段如果画面全被 MP4 编辑列表藏着（比如影片开头先有声音、后有画面），会被拒绝：0.41.0 起报 `COPY_EDITS`，或者报 `JOIN_OPEN_GOP`。从这段声音中间取、在影片第一个关键帧之前就结束的片段，报 `COPY_EMPTY`，它是 MP4 或 MOV 输出的第一个片段时也一样。这种声音不到 50 毫秒时，下一个片段还会开始得太早，压在它上面 | 只复制这个片段的声音，下一个片段接在后面。没有声音可复制时报 `COPY_EMPTY` | 不用改 |
| 0.41.1 | 影片有两条视频流时，用 `Remuxer` 复制成 MP4 或 MOV，第一个片段里第二条视频流的画面可能全部丢掉，也不报错（0.40.6 起）：一种是片段在第一条视频流出现画面之前就结束，比如影片先有声音、后有画面；另一种是第一条视频流的编辑列表在片段开头藏着画面 | 这些片段大多会带上第二条视频流，从它自己在这一段里的第一个关键帧开始。它在这一段里没有关键帧时，以及另外少数情况下，仍会丢掉，也不报错。如果复制会露出它自己的编辑列表藏起来的画面，就报 `COPY_EDITS` | 不用改。报 `COPY_EDITS` 时，把这一段解码再编码 |
| 0.41.1 | MPEG-TS 或 AVI 里的 MP2 帧跨包存放时，跳转可能报 `InvalidData`；这类 AVI（MP2 或 AC-3）跳转后还可能晚出声，或第一帧声音受损 | `Reader` 和 `FrameReader` 会跳过不完整的帧，在 AVI 里还会提前足够多开始解码 | 不用改 |
| 0.41.0 | 在 `Remuxer` 或 `Transcoder` 中跨 MP4/MOV 编辑段接缝直拷音频时，每个接缝都会多带最多 1 秒隐藏的预热声音（`Remuxer` 在回退达到 1 秒时还会报 `InvalidData`），导致解出来的声音偏长 | `Remuxer` 和 `Transcoder` 现会在编辑段接缝处丢弃解码时间不晚于已写出声音的隐藏预热声音包，使复制出的声音长度回到编辑表的真实时长 | 跨编辑段直拷 MOV 音频时，解出的声音长度会缩短回编辑表的真实时长（不再每个接缝多出最多 1 秒） |
| 0.41.0 | 在 `Remuxer` 或 `Transcoder` 中直拷带编辑表的 MP4/MOV 时，可能会复制并显示段间永久隐藏的画面（或在 `Transcoder` 转非 MP4/MOV 时露出隐藏片头）、把回跳的编辑段时间戳挤到相邻刻度上，或丢掉后一段的关键帧 | `Remuxer` 和 `Transcoder` 现会在 `step`/`run` 复制到问题位置时直接报 `FfmpegError::Other(COPY_EDITS)`（`-10046`）拒绝会在输出 MP4/MOV 片头编辑表之外露出永久隐藏画面（保留 `Remuxer` 首段转非 MP4/MOV 时 `starts < 0` 的片头行为）、跨编辑段把显示时间往前钳位、或丢掉后段关键帧的视频直拷（注：`Transcoder` 把带隐藏片头的视频直拷到非 MP4/MOV 容器时，即便单段也会拒绝；单段复制到 MP4/MOV 及无隐藏帧/无回跳的跨段剪口照常零拷贝） | 捕获 `FfmpegError::Other(COPY_EDITS)` 时改用重新编码而非直拷 |
| 0.40.6 | 跳转后，AVI 可能显示错画面，声音可能晚出或开头失真（MP3 最常见，AAC、AC-3、MP2 也会；画面比声音晚开始时，什么声音都会），或白解前一组画面 | 读取器按空视频块和 MPEG 的显示顺序校正画面时间，并让每条声音从剪口之前足够远处开始读（同时读几条也一样），不白解前一组画面 | 不用改 |
| 0.40.6 | 使用 `Remuxer` 或 `Transcoder` 将带编辑表的 MP4/MOV 直拷输出为 MP4/MOV 时，可能在成片开头露出编辑表永久隐藏的画面；剪口跨几段编辑时，`Remuxer` 还可能报 `InvalidData` | 输出为 MP4/MOV 的第一段会在 `Remuxer` 和 `Transcoder` 中用输出编辑表藏住这些画面，声音仍然对齐。跨几段编辑的剪口，`Remuxer` 大多能做成了；后一段在文件里往回跳的，仍可能报 `InvalidData` | 无需修改 |
| 0.40.6 | 跳转后，留在解码器里的一张 HEVC 画面可能影响随后画面的时间 | 读取器丢弃这张画面后也清除它留下的时间记录 | 不用改 |
| 0.40.6 | `keyframes` 和 `keyframe_before` 可能漏掉显示时间早于解码时间的关键帧、列出被 MP4/MOV 编辑表隐藏的关键帧，或在重叠编辑段处返回错误的关键帧 | `keyframes` 按升序只列出可见关键帧，并正确处理负合成偏移和重复的 MOV 索引条目；`keyframe_before` 返回解码 `pos_us` 画面所需的关键帧，即使该关键帧被编辑表隐藏 | 要知道复制从哪里开始，请看 `Remuxer::starts`，不要用 `keyframe_before` |
| 0.40.5 | 拼接末包时长为 0 且 `AVStream.duration` 未设置的非 CFR 视频时，回退读取了容器总时长 `fmt->duration`，导致更长的字幕轨或被丢弃的音轨把下一段起始时间推迟到视频末尾之后（例如从 `1182 ms` 跳到 `3000 ms`） | 非 CFR 接缝推进改为在 `fmt->duration` 之前读取所选视频流自身的 `DURATION` 元数据标签（`HH:MM:SS` / `HH:MM:SS.fffffffff`），仅在单流容器（`nb_streams == 1`）中读取 `fmt->duration`，并在 `Streams::All` 保留长音轨时保持由音轨 lane 推进 | 无需修改 |
| 0.40.4 | 在 Matroska 中拼接 CFR 视频仍会二次舍入包时间戳（±1 ms 抖动，如 60 fps `3×4` 第 5 帧变为 84 ms 而非 83 ms，以及 NTSC 帧率 ±1 ms 偏差）、`end_us` 仅向上校正（导致 90 fps `18×6` 正漂 +6 ms、`30000/1001` `28×16` 正漂 +4 ms），且拼接末包时长为 0 的 VFR Matroska 片段时接缝处会出现重复 PTS | 粗时间基上的 CFR 视频改由全局帧序号单次量化生成时间戳（同步更新 `last_dts` 与 `end`），在两刻度内双向校正 `end_us` 并直接写入精确 CFR `end_us`；非 CFR 整段视频末包时长为 0 时按容器声明时长或正帧步长推进 `end_us`，确保接缝时间戳严格递增（不影响 B 帧重排、音频、字幕及压缩包字节） | 无需修改 |
| 0.40.3 | 在 Matroska 中拼接 CFR 视频每段会累积最多 1 ms 时间戳截断偏移（如 12 段单帧 60 fps 累计偏移 7 ms），且重封装 Matroska `png` 视频流会以 `COPY_CONTAINER` 失败 | 粗时间基上的 CFR 视频跨整段按精确微秒推进结束时间（不影响 VFR、音频、字幕及压缩包字节），且重封装 Matroska 允许 `png` 视频流 | 无需修改 |
| 0.40.2 | 在 MPEG 节目流里跳转，遇到两头都是半帧的 MP2 声音包时可能报错 | 读取器现在能从指定位置读出声音 | 不用改 |
| 0.40.2 | 多段 MP4 的声音比画面先开始时，跳回片头可能跳过最初几张画面 | 后段所需的关键帧即使比首个声音包更早，读取器也能从第一段画面开始读 | 不用改 |
| 0.40.2 | 单线程 HEVC 解码（`threads = 1`）在调用 `Reader::seek` 或 `Reader::seek_keyframe_after` 后偶发先吐出一帧跳转前的旧画面；无多段编辑表但 `mdat` 块偏移乱序的 MP4/MOV 也可能误触发编辑段刷新并丢掉开放式 GOP 帧 | `flush_decoder` 在每次 `avcodec_flush_buffers` 后会排空解码器滞留的残帧；`Reader` 在打开本地或内存 MP4/MOV 时仅用公开接口读取视频轨 `elst`（`mov_has_multi_edit`），确认属于单段编辑表后不再误触发跨编辑段刷新 | 不用改；单线程 HEVC 跳转不再返回旧画面，单段但块序乱排的 MP4/MOV 顺序解码不再误刷新丢帧 |
| 0.40.2 | MP4 或 MOV 的编辑列表隐藏了开放式 GOP 中的关键帧时，调用 `Reader::seek` 跳到这一段最后一张画面之后，可能直接到达片尾，取不到画面 | 返回截至所求时刻最后一张可见的画面 | 不用改 |
| 0.40.2 | 只读声音时，跳转后其他音轨、DTS 或 Matroska 中的 Vorbis 可能晚响或音量偏小 | 读取器会按所选各轨中所需的最长时间提前解码，也计入 DTS 和 Matroska、WebM 中的 Vorbis | 不用改 |
| 0.40.2 | 对有多段编辑的 MP4 或 MOV，在首张画面之前跳转时，后段的时间戳可能让读取器跳过首张画面之前的声音 | 从所求时刻起保留声音 | 不用改 |
| 0.40.2 | 只读声音时，跳转后开头一小段可能无声或偏轻 | 读取器会为 AAC、AC-3、E-AC-3、MP2、MP3 和 Opus 提前解几包声音 | 不用改 |
| 0.40.1 | 多段编辑表（edit list）的 MP4/MOV 在跨段跳转（含回跳及带空白段的正向跳）时，旧解码器参考帧状态可能导致开放式 GOP（如 HEVC CRA/RASL）丢帧；时间戳仍单调的多段编辑表也可能被误判为单段有序索引 | `Reader` 在 MOV/MP4 跨编辑段边界（解码时间/文件位置回退或重复，或紧跟段尾隐藏关键帧）处会先排空再刷新视频解码器，且 `is_in_order` 同时排除文件位置回退/重复与中段隐藏预解码关键帧。注：系统自带旧版 FFmpeg（如 `5.1.9`、`8.0.1`、`9.0.2`）读中间留空编辑段（`media_time == -1`）时仍会多吐画面，属上游 `libavformat/mov.c`（`mov_fix_index`）差异，`7.1.6` / `8.1.4` / `9.0.3` 已修复（内置原生 `9.0.3` 与网页引擎 `8.1.4` 不受影响） | 不用改；多段编辑表 MP4/MOV 跨编辑段解码不再丢帧，时间戳仍单调的多段编辑表也不再误走单段有序索引的 seek 快路径 |
| 0.40.0 | 用编辑列表把几段拼成一部的 MP4 或 MOV（手机和 QuickTime 不重新编码地剪影片，留下的就是这种），`seek` 到一段快结束的位置，有时会落进后一段：那个时刻的画面不出来，出来的是后一段的第一张 | 给出的就是那个时刻显示的画面 | 不用改 |
| 0.40.0 | 单独读取 Matroska 中晚起 Opus 音轨（例如 `mkvmerge` 封装、在未扣除 `CodecDelay` 前写入 `Cues` 的第二音轨）并跳转到该轨起点或之前时，`Reader` 与 `FrameReader` 会跳过首块并错扣下一包的 `CodecDelay` | `to_beginning` 在 Matroska 音频带编码延迟时改经其它流不晚于该簇且早于首条索引减去 `CodecDelay` 的最近关键帧索引条目配合 `AVSEEK_FLAG_ANY` 跳转（`matroska_before`），使解复用器落在该簇或之前且不滤掉首包 | 不用改 |
| 0.40.0 | 在 MP4 和 MOV 里 `seek` 到关键帧附近的某些位置，会多解码一到两段（一段是相邻两个关键帧之间的画面）：不重新编码就剪过开头的影片，是每个关键帧后面的几张；用开放式 GOP 的影片，是每个关键帧前面的几张 | 只从那个时刻以前显示的最后一个关键帧开始解码 | 不用改；这样的 `seek` 变快了，大影片能快几秒 |
| 0.40.0 | 0.39.3 起，紧跟在 `vectorscope` 后面的示波器类滤镜（`waveform`、`histogram`、`thistogram`、`extractplanes`、`vectorscope`）画面可能和以前不一样，几个示波器串在一起的图有的打不开 | 画面和 0.39.3 之前一样 | 不用改 |
| 0.40.0 | 几段录像首尾相接的 MPEG-TS 或 MPEG-PS，`Reader::seek` 之后，后面每一段都会缺掉自己时钟上早于跳转时间的画面和声音 | 找到这个时间的那一段之后，每一段都完整给出 | 不用改 |
| 0.40.0 | 同一份输入里几段录像首尾相接、其中一段没有声音时，`Reader::read_sound` 会立刻给出下一段的声音，播放器就把它配在了没声音那一段的画面上 | 先给出没声音那一段的静音：`Reader::read_sound` 给的是 `Silence`，用过它之后 `read_frame` 遇到时给的是全为零的 `AudioFrame`。这样每段声音都配着自己的画面 | 不用改。要知道一张画面或一段声音是第几段录像的，用 `Reader::recording` |
| 0.40.0 | 同一线程上此前由 `bsf_says` 记录的报错（例如无效显示旋转或编解码标签返回的 `BadArg`）会滞留在 `strerror` 里，覆盖后续同错误码的 `why_says` 或 FFmpeg 报错信息 | 任一线程局部报错槽（`why_says`、`WHY`、`why_is` 或 `bsf_says`）写入新报错时清掉另一槽中同错误码的旧报错，且 `strerror` 先查 `why` 再查 `bsf_why`，新报错不再被旧报错遮挡 | 不用改 |
| 0.40.0 | 转码结束时（无论成功完成还是返回其它错误码）会用工作线程的空状态覆盖调用方线程上原有的 `bsf_says` 报错文字（`t_bsf`） | `Transcoder` 现在仅在失败时传递工作线程的 `t_why` / `t_bsf` 报错，且只清除调用方线程上同错误码的旧信息，保留其它错误码已记住的报错文字 | 不用改 |
| 0.40.0 | 跨包缓冲的音频解码器（如 ASF/WMV 中的 WMA Pro）在刚打开或跳转后会先吐出没有时间戳（`AV_NOPTS_VALUE`）的初始音频帧，导致读流与剪辑丢帧或把声音标到错误时间（跳转后最多偏差数秒） | `undated_receive` 最多暂存 `UNDATED_MAX`（128）帧无时间戳音频，待首个带时间戳帧到达后按精确样本数倒推补齐各帧时间再交付（文件尾或达上限原样放行，跳过 `AVFMT_NOTIMESTAMPS` 与采集输入），一并修正 `Reader`、`FrameReader`、`Transcoder` 与网页引擎 | 原有程序不用改 |
| 0.40.0 | 在 MPEG-PS / VOB 文件中，当一条 AC-3 帧的 7 字节帧头被两个 PES 包切开时，FFmpeg 会把后一个包的时间标给这一帧（晚 32 毫秒且与下一帧同时间），导致从此处起剪晚 32 毫秒、剪到此结束末尾缺最多 32 毫秒声音 | `read_on` 向前查看同一条 AC-3 轨的下一包，若两包共享同一 PES 偏移与时间戳则将前帧回退一帧时长，一并修正 `Reader`、`FrameReader`、`PacketReader`、`Transcoder`、`Remuxer` 与网页引擎 | 原有程序不用改 |
| 0.40.0 | ASF/WMV 中开启比特池（bit reservoir）的 WMAv1/WMAv2 音轨在刚打开或跳转后，FFmpeg 会给首个解码超帧套用固定的 +2 块时间戳偏移（片头偏晚 1 块，使整片播放偏晚 32–64 ms；跳到不完整帧内时偏早 1 块） | `undated_receive` 暂存首个超帧并在连续时按第二帧倒推补齐其时间戳（保留真实多秒静音空档与单包结尾），使 `Reader`、`FrameReader`、`Transcoder` 与网页引擎在打开、跳转和剪辑时声音对齐 | 原有程序不用改 |
| 0.39.3 | 很多含 `vflip`、`vectorscope`、小画面 `gblur`、色度减半奇数尺寸的 `vstack`/`hstack`/`xstack`/`framepack=lines`/`colormatrix`/`tinterlace`/`kerndeint`/`waveform`、奇数 `x` 的 `crop=exact=1`、`ya8`/`ya16` 上的 `alphaextract`/`extractplanes`，或 `crop` 后浮点 `lut3d`/`haldclut` 的滤镜图，以前会崩溃、画错或被拒绝 | 能画对的都会自动加辅助滤镜绕开；无法绕开的（如奇数色度减半尺寸下多分量的 `waveform` `lowpass` `parade`、不足 4 色度行的 `kerndeint`、带 `hsub`/`vsub` 且奇数 `x` 的 `crop=exact=1`，或缺少所需辅助滤镜含 `null`/`copy` 时）会拒绝并写明怎么改；在 `nv12`/`yuv420p10` `crop=exact=1` 图上用命令把 `x` 改成奇数或变化表达式，或在因奇数 `x` 展开后的图上发含 `hsub`/`vsub` 的命令，会返回 `Other(COMMAND_VALUE)` | 不用改，除非程序原先依赖这些图报错、在 `nv12`/`yuv420p10` `crop=exact=1` 里对奇数 `x` 用了 `hsub`/`vsub`，或向其发过奇数 `x` 或 `hsub`/`vsub` 命令 |
| 0.39.3 | `FrameReader` 跳到 Matroska、WebM 的 Opus 或 FFmpeg 8.1 及以上音轨中间时，会把编码器开头的填充采样再扣一次，导致首帧变短（Opus 从 960 变成 648 采样）且晚约 7 毫秒 | `FrameReader` 只对音轨真正的首包扣编码延迟（`take_delay` / `inspect_delay`），在 FFmpeg 5.1 至 9.1 上与顺读一致 | 原有程序不用改 |
| 0.39.3 | `Reader::seek_keyframe_after` 有时会越过下一个关键帧，或者明明还有却回答 `false`。在 MP4 和 MOV 里，画面存放的顺序和显示的顺序不同（有 B 帧），或解码到显示的间隔在片子中途变了，就会这样。分段的 MP4、MPEG-TS、MPEG-PS、ASF、NUT，以及索引没有列全关键帧的 Matroska，不管什么画面都会；文件里写了各段位置（`sidx`）的 MP4 几乎次次如此。拿一个关键帧自己的时间去找，不管什么容器都可能找到下一个，因为这个时间取整到了微秒。用编辑列表拼成的 MP4 或 MOV，还可能停在一个从不显示的关键帧上，或跳过交界处看得见的关键帧 | 去的就是这个时间或以后显示的第一个关键帧，真的没有了才回答 `false` | 不用改 |
| 0.39.3 | 在 MPEG-PS、MPEG-TS 和一些旧 AVI 里跳转后，声音完好也可能在第一次读取时报解码错误 | `Reader` 和 `FrameReader` 从下一整帧 MP2 或 AC-3 接着读。开头只有半帧的 VOB 也能读 | 原有程序不用改。`PacketReader` 仍原样给出数据包 |
| 0.39.2 | 用 `Feed` 拼接录像时，跳过迟到的画面可能把下一段也跳过去 | 如果一帧比上一帧的结束时间早了超过一秒，读取器会清除 `Reader::set_video_skip_before` 设的门槛 | 不用改 |
| 0.39.1 | 写 WMV、WMA 或 ASF 时，`audio_preload` 大于零可能让程序直接退出 | `Writer`、`Remuxer` 和 `Transcoder` 在打开文件前就报 `BadOption`。`Writer` 还会检查 `tee` 和 `segment` 写出的 ASF | 去掉 `audio_preload` 或设为 `0` |
| 0.39.0 | 要读到下一段声音，读取器得先解码路上的每张画面 | `Reader::read_sound` 把这些画面存成压缩包，等程序再要画面时解码 | 不用改。画面和声音共用一个读取器时，画面排满了可以用这个新接口接着读声音 |
| 0.38.4 | MPEG-4 Part 2 视频跳过片尾后，`read_step` 可能重复报告末张画面，第二次给出的时间还更早（FFmpeg 6.1 和 7.1） | `read_passed` 给出的末张画面时间与从头播放时一致 | 无需改动 |
| 0.38.3 | 0.38.0～0.38.2 中，`showcqt,scale` 后的 `histogram`、`thistogram`、`vectorscope` 把 YUV 当成 RGB 来算。接在 `showwaves` 后面，无论中间有没有 `scale`，都把 RGB 当成了 YUV。`scale` 后的 `extractplanes` 也选错了颜色分量。0.37.0 打不开这些带 `scale` 的图 | 示波器和 `extractplanes` 对 `showcqt` 用 YUV，对 `showwaves` 用 RGB。`showwaves,scale,alphaextract` 输出的像素也已修正，FFmpeg 5.1.9 上还修正了 `showwaves,scale,waveform` 的画面 | 0.38.0～0.38.2 能打开的部分滤镜图现在会报错。`showcqt,scale` 后用 `extractplanes` 取 `y`、`u` 或 `v`，`showwaves,scale` 后取 `r`、`g` 或 `b` |
| 0.38.2 | `slim` 报告支持 RTMP，却缺少 FLV。带 RTSP 但没有 TLS 的版本也会报告支持 `rtsps` | `slim` 能推送和接收 RTMP 了。`has_protocol` 会检查 RTMP 所需的 FLV 和 `rtmps`、`rtsps` 所需的 TLS。缺少时，打开地址会报 `NET_NO_PROTOCOL` | 不用改 |
| 0.38.1 | 有些影片在文件里把声音放在同一时刻的画面前面，早好几秒：很多 WMV 是这样；直播录下来的，或者声音和画面一大段一大段轮流存放的 FLV、Matroska、MPEG-TS、NUT 也是。这种影片在 `Reader` 每次 `seek` 之后，以及 `Remuxer` 和 `Transcoder` 从中间截取的片段开头，都会少掉这么长的声音，有时整段都没有声音。`FrameReader` 写了 `start_us` 时，MP4、MOV、AVI 也会少；`PacketReader` 单独读 WMV 的声音时也一样。不读画面、只读几条声音时，除了 MP4、MOV 和 AVI，第一条以外的声音都可能这样少；第一条结束以后，其余几条也会少。声音是 WMA 的，每次 `seek` 之后还可能少最多 0.14 秒 | 每条声音都从 `seek` 去的位置、片段开始的位置响起。它在文件里最多可以比同一时刻的画面或别的声音早 10 秒 | 不用改。`Transcoder` 从这种影片中间截取的片段，不再和 `ffmpeg -ss` 的结果相同：那个命令会丢掉这段声音 |
| 0.38.0 | 10 位的影片和每色 16 位的画面，交给 `h264_nvenc` 会失败：除了最新的几款，显卡的 H.264 只能编 8 位 | 在这种显卡上编成 8 位。`hevc_nvenc` 保留 10 位 | 不用改 |
| 0.38.0 | `h264_nvenc`、`hevc_nvenc` 和 `av1_nvenc`（以前要用系统里的 FFmpeg）没写 `bit_rate` 时，`Writer` 不管多大尺寸都编成约 2 Mbit/s，`Transcoder` 按尺寸和帧率给码率 | 按画质来编，需要多少码率就用多少（[实测](#没有-x264-时的-h264)） | 想和以前一样，写 `bit_rate: 2000000L` |
| 0.38.0 | 在 Linux 和 Windows 上，自带的 FFmpeg 用不了 NVIDIA 显卡，要用就得换成系统里的（`prebuilt = "none"`） | 自带的就能用它解码、编码和缩放（[详情](#nvidia-显卡)）。没有这种显卡的机器一点都不变。有的话，`Hardware::Auto` 会把其他设备不解的影片也交给它。为此，程序旁边的库大了 0.2 MB；下载 Linux 版从小 0.8% 到大 1.2%，Windows 版反而小 1.9%～3.1%，因为这次包压得更紧 | 要用它编码，就在 `has_encoder` 说有的时候写 `h264_nvenc` 或 `hevc_nvenc`。如果只是为了这个才写 `prebuilt = "none"`，可以去掉 |
| 0.38.0 | 有些滤镜图里 `waveform` 画出来的颜色不对，`ffmpeg` 命令也一样：RGB 画面用 `filter=flat`、`aflat`、`chroma`、`xflat`、`yflat` 时（`format=gbrp,waveform=filter=flat`）；用某些版本的 FFmpeg，高于 8 位的 YUV 画面前面接了按 RGB 处理的滤镜时（`format=yuv420p10,curves=vintage,waveform`）。高于 8 位的画面经过 `extractplanes` 或 `alphaextract` 再接 `histogram`、`thistogram`、`vectorscope` 也会 | 颜色是对的 | 这样的 `waveform` 现在给出的是 YUV 画面，后面要写 `extractplanes=y`，写 `g` 会报错 |
| 0.38.0 | 每个版本、不管用哪份 FFmpeg，画面带透明度、后面又都不收透明度（例如 H.264 编码器）时，`waveform` 画刻度线（`waveform=g=green`）或画透明度那一路（`waveform=c=8`）会让程序崩溃，`histogram=c=15:d=overlay`、`thistogram=c=15` 也会 | 能画 | 不用改 |
| 0.38.0 | 用 FFmpeg 7.0 以上时（包自带的那份也是），有些滤镜图一打开程序就崩溃。0.30.1 到 0.37.0，`waveform` 接在几乎什么格式都收的滤镜后面（`drawbox`、`drawgrid`、`negate`、`curves`、`fade`、`colorbalance`、`oscilloscope`、`pixscope`、`datascope`），画面又是 RGB 时会这样，而 `Filter` 收到的画面就是 RGB，例如 `drawbox,waveform`；`thistogram` 接在这类滤镜后面，每个版本都这样；`alphaextract` 接在它们后面、画面是 `nv12` 这类格式时也是。另外，`waveform` 直接接在输入后面会报 `BadGraph`，16 位画面直接接 `histogram`、`vectorscope` 也会 | 前面接什么都能画（画面没有透明度时，`alphaextract` 和别处一样报错）。打开这样的图多花 1 到 5 毫秒，别的图不变 | 不用改。以前照 `message()` 说的在 `waveform` 前面写了 `format=yuv444p` 的，现在可以去掉；去掉后画的是红、绿、蓝，不再是亮度和颜色 |
| 0.37.0 | 在 Mac 上用系统的 FFmpeg（`prebuilt = "none"`）6.1 到 7.0 时，`hevc_videotoolbox` 编的 HDR 影片在 MP4、MOV、Matroska 里红绿颜色不对，`prores_videotoolbox` 编的 HDR 影片读出来成了普通影片 | 颜色是对的 | 不用改。错在文件里，以前这样编的影片要重新编 |
| 0.37.0 | 用系统的 FFmpeg 7.0（`prebuilt = "none"`）时，这个包编译不过：不认识 `AV_PKT_DATA_FRAME_CROPPING` | 能编译了 | 不用改 |
| 0.36.0 | 影片的声音比画面先开始时，`seek(0)` 或者 `seek` 到第一张画面之前的位置，都会直接跳到第一张画面，中间的声音就丢了。MP4、MOV、MPEG-TS、NUT 都这样，WMV 除了 `seek(0)` 也这样，Matroska 只在画面晚约 5 秒以上时这样；`.mpg` 和 `.vob` 多半下一次读就报 `InvalidData` | 声音从 `seek` 去的位置开始，和在影片别处一样 | 不用改 |
| 0.36.0 | 列给滤镜的文件不存在或者读不了时，报错里没有说原因。同一个文件列了两次（本名和链接），滤镜拿到的总是写在前面的那个名字，而 `lut3d` 靠文件名的结尾认格式 | `message()` 会说它不存在，或者系统给的原因。滤镜拿到的就是描述里写的那个名字 | 不用改 |
| 0.36.0 | `Transcoder::hardware()` 只看编码器的名字：用了系统自带的编码器，`encode` 就是 `true`，在 Mac 上 `zero_copy` 也常常是，哪怕实际是软件在编。说错的有：Windows 上的 `h264_mf`；还有 0.35.0 为止的 Mac：宽或高超过 4096 的 H.264、虚拟机里的全部 H.264、写了选项 `require_sw` 的。Mac 上的虚拟机里解 HEVC 的是苹果的软件，`decode` 和 `Reader::uses_hardware()` 却是 `true` | 说的是实际由谁来做，这几种情况都是 `false`，`zero_copy` 也是（[详情](#从文件到文件transcodetranscoder)） | 不用改。程序如果按其中哪一个决定怎么做，现在可能会走另一条路 |
| 0.35.1 | 一台 Mac 上同时开着三十个以上编码器时（别的程序开的也算），编出来的 H.264 片子可能哪儿都放不出来，也不报错：文件头是芯片写的，画面却是苹果的软件编的。0.27.1 到 0.35.0 都这样；HEVC 只有写了 `allow_sw=1` 才会。另外，每编一部都要多开一个编码器，只为了试试芯片行不行 | 文件头和画面一定出自同一个编码器：先用芯片，没有空位就马上再试一次，还不行就用苹果的软件 | 不用改。那种时候编出来的片子要重编一遍：用 `Reader` 读它会得到 `InvalidData` |
| 0.35.1 | `Filter` 的滤镜图以 YUV 结尾时（例如用了 `overlay`、`hue`、`chromakey`），由 FFmpeg 自己的 `scale` 把画面转成 RGBA（`Rgba8`），这一步比图里其余部分加起来还慢 | 改用 `Reader` 出画面的那套循环来转。用 `overlay` 在 1080p 上叠一张小图，处理器时间减半。真实影片里 99% 以上的数值不变，其余差 1 或 2；不透明度不变。打开这样的图要多花近一倍时间：用 `overlay` 时以前 0.9 毫秒，现在 1.6 毫秒 | 不用改，除非程序会把画面和存好的逐字节比较 |
| 0.35.0 | 字幕里有哪个字体都没有的字时，`transcode` 把它画成方框，算成功。很多 Linux 上只有西文字体，中文字幕就全是方框 | 以前能出片的，现在会报错：`transcode` 和 `measure` 返回 `Other(ffmpeg::NO_FONT)`，`message()` 里写明是哪些字、该装什么。`measure` 也报，是为了分两遍压缩时第一遍就告诉你，不用等几个小时后的第二遍。只缺表情或别的符号时照旧出片，`drawtext` 里缺的字也照旧不报（[字幕用哪个字体](#字幕用哪个字体)） | 装一个有这些字的字体，或者自己带。缺字也要出片的，用 `Transcoder`，它没有变 |
| 0.35.0 | 有些滤镜图 FFmpeg 自己会弄错，以前照样能打开，然后程序崩溃或者画面不对。涉及 `vstack`、`xstack`、`framepack`、`minterpolate`、`ahistogram`、`datascope`、`avsynctest`，比如用 `vstack` 把两张 241 行高的 `yuv420p` 画面上下拼起来 | 以前能打开的，现在会报错：这样的滤镜图报 `BadGraph` 或 `Limit`，`message()` 写明该怎么改（[有哪些](#安全)） | 照 `message()` 说的改：`vstack`、`xstack` 把高改成偶数（每路输入前加 `scale=640:-2`），`framepack` 去掉透明（每路输入前加 `format=yuv420p`），`minterpolate` 用 `mc_mode=obmc` |
| 0.35.0 | 每张画面转成 RGBA，都在来要它的那个线程上做；`ReadOptions` 的 `threads` 只管解码 | 核有富余时，大画面由最多四个线程分着转（[详情](#具体行为)），不会超过 `threads` 写的数目；结果逐字节相同 | 不用改。写 `threads: 1` 就和以前一样，全部在读的那个线程上做 |
| 0.34.0 | `Clip` 没有 `hardware` 字段，`transcode` 始终用处理器解码 | 新增 `Clip.hardware`（`clip()` 默认 `Hardware::Off`），`transcode` / `Transcoder::open_url` / `measure` 新增 `hardware` 参数，以及 `Transcoder::hardware()` | 把 `Clip::{ .. }` 写全的程序补上 `hardware: Hardware::Off`；用 `clip()` 或 `..clip(..)` 的不用动 |
| 0.33.0 | `files` 里只能写绝对路径，写相对路径会报 `BadArg`，`message()` 也不说原因 | 相对路径也能写，从打开滤镜时程序所在的文件夹算起（[详情](#安全)）。列出的文件不存在或者不能用时，`message()` 会写明是哪一个；写的是相对路径，还会写出它指向哪里 | 不用改 |
| 0.32.0 | Matroska（MKV、WebM）在 `seek(0)` 之后，声音和刚打开时不一样。声音比画面先开始时，会少掉第一张画面之前的那一段：Opus 少 13.5 毫秒，画面开始得越晚少得越多。不读画面、同时读几条音轨时，会少掉第一条开始之前其他音轨的声音。只读声音的 Opus，开头会多出编码器垫在前面的那一段（libopus 是 6.5 毫秒）；用 FFmpeg 8.1 及以后的版本时，凡是比画面晚开始的声音也会这样（AAC 是 21 毫秒）。这些版本还会让 AAC 开头的 12 毫秒出错 | 和刚打开时的声音相同，除非画面比声音晚约 5 秒以上才开始 | 不用改 |
| 0.32.0 | 刚打开、声音还没读到过就 `seek`，声音会晚一点才开始。Opus 用哪个版本都会晚，晚的正是编码器垫在开头前面的那一段（libopus 是 6.5 毫秒）；AAC 用 FFmpeg 9.0（自带的就是这一版）时最多晚 21 毫秒，从 Matroska 里读时，用 8.1 也一样 | 和读过之后再 `seek` 的起点相同。只有一种例外：某条音轨比别的晚约 5 秒以上才开始，而这次 `seek` 或 `seek_keyframe` 去的位置在它之前，那么它的开头会多出编码器垫的那一段，最多 21 毫秒 | 不用改 |
| 0.31.0 | 索引在末尾的 MP4，从不能只取一部分的服务器或者管道里读：`Reader` 和 `Remuxer` 报 `Other(-5)`（`Input/output error`），`Transcoder` 报 `InvalidData`；画面是 H.263 或 MPEG-4 Part 2 的，`Remuxer` 报 `Other(-22)`，`Transcoder` 报 `NoStream` | 报 `Other(INDEX_LAST)`，错误信息写明原因和办法（[详情](#具体行为)）；报过之后再 `seek` 也是这个错误，以前会成功 | 不用改 |
| 0.31.0 | 用 `text` 和 `gpl` 画中文字幕，要自己找好字体：Linux 上不看系统里的字体，没写 `fontsdir` 就一个字都没有，也不报错；macOS（15、26、27 都试过）画成方框。字幕点名一个这台 Mac 没装、但苹果提供下载的字体时，程序会停下来，等人在弹出的窗口里点一下 | Windows、macOS、Linux 上都用系统里装的字体。要的那种没有、画不出来或者缺字，就换一个有这些字的，不弹窗口（[字幕用哪个字体](#字幕用哪个字体)） | 不用改。以前写的 `fontsdir` 和 `FontName` 照样有效 |
| 0.31.0 | 一个字体都没有时，`subtitles` 和 `ass` 不画这些字幕，算成功，用系统里的 FFmpeg 也一样 | 返回 `Other(ffmpeg::NO_FONT)`，`message()` 里写着该装什么 | 装一个字体，或者自己带。想要没有字幕的画面，用 `Filter`，写 `check_text=true` |
| 0.31.0 | 程序在第一次调用之后装的日志回调，画 `subtitles`、`ass` 字幕时也一直留着 | 每次画这两种字幕，都会换回这个包的：没有字体这件事，只有 libass 的日志会说 | 不用改。要 FFmpeg 的全部日志，等滤镜关掉以后再装一次你的 |
| 0.30.0 | `Input` 以前没有 `decoders` 字段，`input` 要传两个参数 | 新增 `Input.decoders`（`-i` 前的 `-c`），`input()` 补上默认值 | 直接写 `Input::{ .. }` 的程序改用 `input()`；调用 `input(format, options)` 的不用动 |
| 0.30.0 | `VideoConfig` 没有 `rotation` / `mirrored`，`StreamInfo` 没有 `mirrored` | `VideoConfig` 新增两者（供 `encoder = "copy"` 用），并读回 `StreamInfo.mirrored` | 把 `VideoConfig::{ .. }` 写全的程序补上 `rotation: None, mirrored: None`；用 `..video_config()` 的不用动 |
| 0.30.0 | `VideoConfig` 以前没有 `keyframes` 字段 | 新增 `VideoConfig.keyframes`（`video_config()` 默认 `Keyframes::Auto`） | 把 `VideoConfig` 写全的程序补上 `keyframes: Keyframes::Auto`；用 `..video_config()` 的不用动 |
| 0.29.0 | 要往画面上画字（`subtitles`、`ass`、`drawtext`），或者用 x264、x265，得链接系统里的 FFmpeg，或者自己编一份，报错也是这样说的 | 两样都有现成的，写 `prebuilt = "text"` 或 `prebuilt = "gpl"` 就行（[各有什么](#带哪一份-ffmpeg)），报错会说该写哪一行 | 不用改。只为这几样写了 `prebuilt = "none"` 的，可以改成 `"text"`；程序是 GPL 的，可以改成 `"gpl"` |
| 0.29.0 | 有的 Windows 自带的 `tar` 不认 xz，比如 Windows Server 2022。在那里第一次编译会报错；`PATH` 里有别的软件带来的 `xz` 时，会一直卡住 | 给 Windows 的压缩包改成 `.tar.gz`，Windows 自带的 `tar` 都认，什么都不用装。要多下 3 MB | 不用改 |
| 0.29.0 | 有些 SDR 影片只在容器里写了颜色用哪个矩阵，流里没写（HEVC 可能这样）。这时不看容器，按画面高度选常用的那个 | 按容器写的来；HEVC 要 FFmpeg 8.1 或更新的版本，自带的就是。两者不同时颜色会有一点变化，比如高度不到 720、却写着 BT.709 的 | 不用改 |
| 0.28.0 | 流里写明要裁掉左边或上边的 H.264 和 HEVC 影片，画面不对。VideoToolbox 给的尺寸对、位置错：该裁的还在，右边或下边却少了同样多；VAAPI、Direct3D 11 和 CUDA 给的一点没裁；FFmpeg 自己的解码器在左边最多会留下 62 个像素 | 正好是流里写明的那一块，尺寸和 `info` 说的一样 | 不用改 |
| 0.27.1 | 在 Mac 上，宽或高超过 4096 的画面（例如 5K 录屏）编不成 H.264，虚拟机里多大的都编不成，报错里有 `Cannot create compression session` | 自动改用苹果的软件编码器，[按码率来编，慢一些](#没有-x264-时的-h264) | 不用改。宁可报错的，写 `options: [("allow_sw", "0")]` |
| 0.27.1 | 画面的大小超出 H.264 编码器的范围时（Linux 上像素比 4096x2304 多，Windows 上超过 8192x4320，还有太小的），报错是 `Other(..)`，看不出该怎么办 | 报错是 `BadArg`，写明[最大能多大、可以怎么办](#没有-x264-时的-h264) | 按 `Other(..)` 来判断的，改成 `BadArg` |
| 0.27.0 | 链接系统里的 FFmpeg，要自己先装 | 在 Linux（x86-64、arm64）、macOS 和 Windows 上改用自带的一份。它是 LGPL 许可，H.264 由别的编码器来编，同一行代码得到的[文件会不一样](#没有-x264-时的-h264)；也没有 `libx264`、`libx265`、SRT、`subtitles`、`drawtext`，Linux 上还没有 `https`。第一次编译要联网下载它（9～12 MB）；`pionc build` 会在程序旁边放六个库（28～37 MB，`slim` 是 11～15 MB）和 `licenses/ffmpeg/`，那里要是已有同名而不是它写的文件，就停在 `E_PREBUILT_FETCH` | 能接受就不用改，只是发布时要[带上这些库](#安装和许可证)。想和以前一样用系统里的，或者用自己编的，在程序的 `pion.toml` 里加 `[link.dep.ffmpeg]` 和 `prebuilt = "none"`（[怎么写](#用系统里的-ffmpeg)） |
| 0.27.0 | 给 iOS、Android、Alpine 和其他处理器写的程序，只用 `cc_flags` 就能带上自己的 FFmpeg | `pionc` 停在 `E_PREBUILT_SELECT` | 同样加上 `prebuilt = "none"` |
| 0.27.0 | 在 Linux 或 Windows 上同时用 `ffmpeg` 和 `ffmpeg_devices`，不用多写什么 | 链接不过，链接器的报错里有 `prebuilt_none` | `ffmpeg_devices` 升到 0.3.0 或更高（有了这项检查），并同样加上 `prebuilt = "none"` |
| 0.27.0 | 不写 `bit_rate` 时，`h264_mf` 和 `hevc_mf` 不管画面多大，都只有约 1 Mbit/s | `h264_mf` 按画质来编，需要多少码率就用多少（[实测](#没有-x264-时的-h264)）；`hevc_mf` 按尺寸和帧率给码率 | 想和以前一样，写 `bit_rate: 1000000L` |
| 0.27.0 | 不写 `bit_rate`、`g`、`profile` 时，`libopenh264`（包括系统里的）不管画面多大都是约 2 Mbit/s，没有切换镜头的影片只有一个关键帧，档次是 Baseline | 按尺寸和帧率给码率，并加上 `qmin=24`；最多隔 250 张画面就有一个关键帧；档次是 High（[实测](#没有-x264-时的-h264)） | 想和以前一样，写 `bit_rate: 2000000L`，再加选项 `profile=constrained_baseline` 和一个很大的 `g` |
| 0.27.0 | 不写 `bit_rate` 时，`h264_videotoolbox` 和 `hevc_videotoolbox` 在 `Writer` 里只有 200 kbit/s，在 `Transcoder` 里按尺寸和帧率给码率，动作多的影片不够用 | 在 Apple 芯片的 Mac 上，两个都按画质来编（[实测](#没有-x264-时的-h264)）；在别的 Mac 和 iOS 上，按尺寸和帧率给码率 | 想自己定，写 `bit_rate` |
| 0.26.0 | MP4、MOV、Matroska、AVI、FLV 文件断掉时，`Transcoder` 和 `transcode` 转出一部较短的影片，并且算作成功 | 全部转完后报 `INPUT_CUT`（[哪些文件看得出来](#断掉的文件input_cutkeep_cut)）；`transcode` 不留文件 | 想留下能转的部分：报这个错之后调用 `stop`，再一直 `step` 到 `done` |
| 0.26.0 | 标明有限范围的灰度影片（`gray`、`gray10le`、`ya8` 等）被当成全范围：黑读出来是 16，白是 235 | 黑是 0，白是 255，和播放器显示的一样；`ffmpeg` 命令则原样留着这些数值 | 程序里自己拉伸过的，要去掉那一步 |
| 0.26.0 | `Writer` 写出的灰度影片，数值是全范围的，但 HEVC 和 AV1 的会被当成有限范围，H.264 的读回来是有限范围的 YUV：播放器里对比度都偏高 | 会写明是全范围 | 新写的不用管。以前写的，用[码流过滤器](#复制时改数据包bsf)复制一遍就能改正：`hevc_metadata=video_full_range_flag=1`、`h264_metadata=video_full_range_flag=1` 或 `av1_metadata=color_range=pc` |
| 0.26.0 | 高 720 像素及以上的 `xyz12`（数字影院）画面颜色不对，绿色最多差 12%，写出来的也不对；用 `Rgba16` 时一律偏亮，最多 0.4%，缩放过的最多差 12% | 每个颜色和精确值最多差 8 位的一级，和 `ffmpeg` 命令一样 | 不用改 |
| 0.26.0 | 标明为 `xyzp12` 的裸视频（CIE XYZ，分三个平面，FFmpeg 9.1 新增的格式）会被当成 YUV 来读：颜色是错的，也不报错。只有 0.25.0 这样 | 报 `Other(-38)`，`message()` 写明是这种格式：FFmpeg 自己也不会转换它 | 裸视频换成别的像素格式。用 0.25.0 转出来的颜色是错的 |
| 0.26.0 | HDR 转成 SDR、每色 8 位的画面（`Rgba8`）先由 swscale 转换，再逐个像素处理 | 直接从视频自己的数值算出，更接近公式，这一步的耗时只有以前的五分之一到三分之一 | 不用改，除非程序会把画面和存好的逐字节比较 |
| 0.26.0 | FFmpeg 5.1 读不了 NV16 的画面，8.0 之前读不了 NV20 的画面：`Other(-38)`，只说「Function not implemented」 | 任何尺寸和位深都能读，和用新版 FFmpeg 时一样 | 不用改 |
| 0.26.0 | 遇到当前 FFmpeg 不会转换的像素格式，`Other(-38)` 的 `message()` 只说「Function not implemented」 | 会写明是哪种格式、哪个版本的 FFmpeg，以及该怎么办 | 不用改 |
| 0.25.0 | 常见 YUV 格式转成每色 8 位的画面（`Rgba8`）由 swscale 完成：相邻像素反差极大时，个别像素会错得很远；10 位全范围的画面平均偏暗 0.35 级 | 原尺寸时，每个颜色和精确值最多差一级。从 `Reader` 拿 RGBA 画面也快得多：1920 x 1080 的 H.264，连解码在内，每张用的处理器时间从 27.2 毫秒降到 9.9 毫秒（Linux，x86-64），从 10.9 毫秒降到 4.3 毫秒（Apple M5 Pro）。4K（每色 8 位、不用转换 HDR）在六台 Linux 机器上最多比 `ffmpeg` 命令多用 6 % | 不用改，除非程序会把画面和存好的逐字节比较：多数影片会有少量像素差一级 |
| 0.25.0 | FFmpeg 把错误打印到程序的 stderr，遇到断掉的文件会刷几百行 | 默认不再往 stderr 打印，原因在 `message()` 里（[详见](#具体行为)） | 不用改。想和以前一样，用 `set_log_level(ffmpeg::LogLevel::Error)` |
| 0.25.0 | 只有 `check_text` 和网络连接会换掉程序自己装的日志回调 | 第一次打开任何东西时就会换掉 | 在那之后再装你自己的 |
| 0.25.0 | 用 FFmpeg 9.1 时，Matroska（MKV、WebM）在 `seek(0)` 之后，声音从约 -21 ms 开始：多出了编码器垫在开头前面的那一段 | 和刚打开时一样从 0 开始 | 不用改 |
| 0.24.0 | MP4、MOV、Matroska、AVI、FLV 文件断掉时，`Reader` 在断点返回 `None`，前面有时还会多一张花掉的画面 | 给完所有完整的内容后返回 `Err(Other(INPUT_CUT))`（[哪些文件看得出来](#断掉的文件input_cutkeep_cut)） | 想和以前一样当成结尾，就把这个错误当 `None` 处理 |
| 0.24.0 | `picture_at` 要的画面在断点之后时返回 `None` | 返回 `Err(Other(INPUT_CUT))` | 同上 |
| 0.24.0 | `remux` 和 `Remuxer` 把这种文件复制成一部较短的影片，末尾还带半个数据包，并且算作成功 | 报 `INPUT_CUT`，不留下文件 | 想留下能读的部分，用 `remux_keep_cut` 或 `Remuxer::create(.., keep_cut=true)`，它们也会告诉你后面丢了一段 |
| 0.24.0 | 服务器上的 MP4、MOV、AVI、FLV 文件本身断了时，`Remuxer::open_url` 照样以 `done` 结束 | `step` 报 `INPUT_CUT` | 先调用 `stop`，再一直 `step` 到 `done`，就能留下已经收到的部分，和连接断开时一样 |
| 0.21.1 | 有完整索引的基本匀速视频如果个别帧间隔不齐（例如剪口拼接处），可能会报出真实帧率的几倍（30 帧报成 60、120 或 240 帧） | 当 `av_guess_frame_rate` 高出 `avg_frame_rate` 25% 以上、流有完整包索引且至少 90% 的帧间隔落在中位数 ±10% 以内时，`Reader::info` 和帧时长改用这些间隔平均值的倒数（真变速视频与无完整索引的封装不变） | 不用改 |
| 0.20.0 | 如果 MPEG-TS 文件的时钟在两个关键帧之间回拨不到一秒，而且拨到了片段开头之前，`Remuxer` 会丢掉从那里到下一个关键帧的画面，而且不告诉任何人 | 画面一张不少。时钟一直往前走的文件，复制结果和以前一样 | 不用改 |
| 0.19.0 | 从 Matroska 复制到 Matroska 时，附件（字体）会丢掉 | 用 `Streams::All` 时会带过去，所以新文件会大一些，流也多几条 | 不用改；不想要就用 `Streams::Only` 列出要的流 |
| 0.19.0 | 片段从文件中间开始时，时间码仍是整个文件开头的 | 是片段自己第一张画面的时间码 | 不用改，除非程序自己已经把它往后推过 |
| 0.16.0 | `Writer` 写进 MP4 和 MOV 的 H.265，以及 HLS、DASH 和分段文件里 MP4 小段中的 H.265，标记是 `hev1`，iPhone 和 QuickTime 不肯播放 | 标记是 `hvc1`，和 `Remuxer` 一直以来的一样。只有编码器没把参数集（VPS、SPS、PPS）放进文件头时，才仍然是 `hev1`。直接复制的流（比如来自 MPEG-TS）如果中途换了参数集，新的那些留在画面数据里，标记也是 `hvc1` | 不用改。以前写的文件，可以用 `ffmpeg -i old.mp4 -c copy -tag:v hvc1 new.mp4` 修好 |
| 0.15.0 | 用 `Writer` 写 `hls`、`dash`、`segment` 或 `image2` 时，如果有一段写不进去（例如磁盘满了），常常什么都不说：`finish` 成功了，那一段却没有，或者只有半截 | 下一次 `write_*` 或者 `finish` 会报告这个错误 | 不用改；想丢下那一段继续，就给 `hls` 和 `dash` 写选项 `ignore_io_errors=1` |
| 0.15.0 | `Reader::open_url` 的 `network(options=..)` 也接受解封装器的选项（`probesize`、`analyzeduration`、`fflags`、`max_delay`），连 `enable_drefs`、`safe` 这类也接受 | `Other(INPUT_OPTION)`；任何输入都不允许的是 `Other(INPUT_REFUSED)`。都在发出任何请求之前就报告 | 前一类写进 `ReadOptions.input`：`ffmpeg::input("", [("probesize", "100000")])` |
| 0.15.0 | `segment` 没有常用的编码器：不写名字就是 `NoCodec` | 用每一段自己的格式常用的编码器 | 不用改 |
| 0.14.0 | 写本地文件时，可能通过封装格式连上网络：`tee` 的某一路输出是网址，或者用了 `hls_segment_filename` | `Other(NET_NOT_ALLOWED)` | 用 `Writer::open_url`，写上 `network(protocols=["file", ..])` |
| 0.14.0 | 写本地文件时可以用 `fifo`、`rtsp` 和 `sap` 格式，`tee` 可以用 `use_fifo` 或 `fifo_options`：FFmpeg 打开它们的输出时，没有办法检查 | `BadArg` | RTSP 用 `Writer::open_url`。`tee` 里慢的那一路会拖住其他几路；请单独为它开一个写入器，放在另一个线程上 |
| 0.14.0 | FFmpeg 8.1 之前，`tee` 有一路输出失败时会丢下它继续，而且不告诉任何人（7.1.6 已修好） | 不管哪个版本的 FFmpeg，整个写入都以 `Other(OUTPUT_FAILED)` 失败 | 允许失败的那一路，在它的选项里写 `onfail=ignore` |
| 0.11.0 | 用任何 FFmpeg 都会打开 DASH 清单，而 8.0 之前的一些版本会去连接清单里写的地址 | FFmpeg 8.0 之前是 `Other(DASH_REFUSED)`，不管来自文件、字节还是按需取的数据；8.0 起没有变化 | 用 `ffmpeg_stream` 播放 |
| 0.11.0 | 如果 FFmpeg 带有 AviSynth，就会执行 AviSynth 脚本 | `Other(SCRIPT_REFUSED)` | 用 AviSynth 自己的工具执行脚本，再打开它写出的视频 |
| 0.7.2 | FFmpeg 7.1 之前，可变帧率的文件用 NVIDIA 编码器（`h264_nvenc`、`hevc_nvenc`）会以 `Other(-22)` 失败 | 可以用了；那些版本会弄错 B 帧的时间，所以编码时不用 B 帧 | 不用改 |
| 0.7.2 | NVIDIA 显卡在画面取回途中出错时，那张画面可能是乱的：9 之前的 FFmpeg 不会报告 | 这张画面也由 FFmpeg 自己的解码器给出，和其他故障一样 | 不用改 |
| 0.7.2 | 宽或高是奇数的影片，从 NVIDIA 显卡出来时比 `Reader::info` 说的多一列或一行；高是奇数时，颜色还略有偏差 | 尺寸和影片一致。高是奇数的交给 FFmpeg 自己的解码器 | 不用改 |
| 0.7.1 | `open_memory` 写 `f4v` 和 `psp`，带选项 `movflags=+faststart` 时，会在 `finish_bytes` 失败，和 0.6.0 之前的 `mp4` 一样 | `open_memory` 直接返回 `BadArg` | 去掉这个选项，或者写到文件 |
| 0.7.0 | 用 `upright` 时，像素偏窄（宽小于高）的画面会变窄 | 改为变高，一行都不会少。如果那样会超过上限，就和以前一样变窄 | 尺寸从 `Reader::info` 或画面本身取，给编码器之前取成偶数 |
| 0.6.0 | `video: false` 同时 `video_stream` 是负数：负数被忽略 | `BadArg` | 让 `video_stream` 保持 `None` |
| 0.6.0 | 第二遍编码（`measured`）没写 `encoder` 时，用封装格式常用的那个 | `BadArg` | 写明编码器，和 `Writer::measure` 用的相同 |
| 0.6.0 | `Filter::send` 接受 `samples` 和 `pcm` 长度对不上的声音，并以长度为准 | `BadArg` | 填每个声道真实的采样数，或者填 0，表示 `pcm` 里有多少算多少 |
| 0.6.0 | `open_memory` 带选项 `movflags=+faststart` 时，会在 `finish_bytes` 失败 | `open_memory` 直接返回 `BadArg` | 去掉这个选项，或者写到文件 |
| 0.6.0 | 用 `Pixels::Rgba16` 时，来自 10 位灰度，以及经过缩放的 10 位 RGB 的白色是 65472；介于 0 和最大值之间的 alpha 最多差 0.2% | 白色是 65535，alpha 正确 | 不用改，除非程序会比较精确的数值，或者自己做过补偿。`Rgba8` 和以前一样 |
| 0.6.0 | 用 `upright` 时，如果像素偏宽，拉宽后会超过上限的画面就保持存储时的尺寸，所以形状不对 | 宽度不变，改为变矮 | 尺寸从 `Reader::info` 或画面本身取，不要写死 |
| 0.6.0 | `Cue.styled` 里的 `\h` 会原样以这两个字符写进 SubRip、WebVTT 和 MP4 | 写成不换行的空格（U+00A0） | 不用改；自己替换过它的程序可以不再替换 |
| 0.5.0 | HDR 画面的颜色按存储时的样子给出 | 转成 SDR 给出 | 想要以前的方式，写 `hdr: ffmpeg::Hdr::Keep` |

## 安装和许可证

在 Linux、macOS 和 Windows 上都不用另装 FFmpeg。第一次运行 `pionc build` 时，它会从本仓库的发布页下载 FFmpeg 9.0.3，核对包里写的 SHA-256，把六个库放到程序旁边，许可证放在 `licenses/ffmpeg/`。发布程序时把它们一起带上。

从 Pion 0.2.0 起，解开 `.tar.xz` 不再需要系统的 `xz` 命令。如果用的是更早的 Pion 和精简的 Debian 或 Ubuntu 镜像，先运行 `apt install xz-utils`。

从 Pion 0.2.1 起，用 MinGW 默认设置编译的 Windows 程序不用再单独带 `libwinpthread-1.dll`。如果编译时用的 Pion 更早，MinGW GCC 低于 16 且采用 POSIX 线程，程序可能还需要它。运行 `pionc diag deps app.exe` 检查一下。如果列出了这个 DLL，就用 Pion 0.2.1 或更高版本重新编译，或者把配套的 DLL 放在程序旁边。

### 带哪一份 FFmpeg

你来选，在你程序的 `pion.toml` 里写一行：

```toml
[link.dep.ffmpeg]
prebuilt = "text"
```

| 写什么 | 你的程序可以是什么许可 | 里面有什么 | 谁该用 |
| --- | --- | --- | --- |
| 不写 | 什么许可都行，不开源也行（这份 FFmpeg 是 LGPL 2.1 或更高版本） | FFmpeg 自己的解码器和滤镜，只缺属于 GPL 的滤镜。能编 H.264（[不是 x264](#没有-x264-时的-h264)）、H.265（macOS 和 Windows 上都能编，Linux 上用 NVIDIA 显卡或 VAAPI）、AV1、VP8、VP9、Opus、MP3、AAC 等。不能往画面上画字 | 大多数程序 |
| `prebuilt = "text"` | 什么许可都行，不开源也行（这份是 LGPL 3） | 和上面一样，再加 `subtitles`、`ass`、`drawtext` 三个滤镜 | 要把字幕、标题或文字水印画到画面上的 |
| `prebuilt = "gpl"` | **带着它发布的程序自己也得是 GPL，要公开源码。**只在自己的机器上跑、不给别人的，不受影响 | 和 `text` 一样，再加 x264、x265，和 FFmpeg 里属于 GPL 的滤镜，例如 `eq`、`boxblur`、`hqdn3d`、`delogo`、`cropdetect` | 本来就是 GPL 的程序，还有只跑在自己服务器上的服务 |
| `prebuilt = "slim"` | 什么许可都行，不开源也行（和第一份一样，LGPL 2.1 或更高版本） | 只有常见影片用得到的（[清单，英文](bundled/README.md#what-is-in-it)），包括 FLV 和 RTMP。没有 RTSP 和软件 AV1 编码器，不能往画面上画字。Linux 和 Windows 上带了 `av1_nvenc`，显卡支持时能编 AV1 | 体积要小的程序 |
| `prebuilt = "none"` | 看[系统里的 FFmpeg](#用系统里的-ffmpeg) 是什么许可，Debian 和 Homebrew 的都是 GPL | 看系统里那份编进了什么 | 要在 Linux 上打开 `https` 地址、用 SRT 的，还有在 Linux 和 Windows 上用 `ffmpeg_devices` 录制的 |

要下载多少，放在程序旁边占多少（连许可证），单位都是 MB：

| 系统 | 不写 | `text` | `gpl` | `slim` |
| --- | ---: | ---: | ---: | ---: |
| Linux x86-64 | 11.7, 34 | 12.5, 37 | 14.5, 52 | 4.9, 16 |
| Linux arm64 | 10.1, 27 | 10.9, 30 | 13.0, 38 | 4.2, 12 |
| macOS arm64 | 9.4, 28 | 10.1, 30 | 11.6, 38 | 3.5, 11 |
| macOS x86-64 | 12.1, 37 | 13.0, 39 | 14.8, 53 | 4.6, 15 |
| Windows x86-64 | 14.3, 34 | 15.4, 37 | 18.4, 52 | 6.0, 15 |

### 下载不下来的时候

下载断了，`pionc` 会自己从断的地方接着下；实在下不完，下次编译还会接着来。大陆常常连不上 GitHub，最管用的是代理：设好 `https_proxy`，`pionc` 会用它，`pionc add` 取这个包时用的 `git` 也会用它。如果只有 FFmpeg 下不来，换个镜像也行，镜像地址顶替原地址开头的 `https://`：

```sh
export PION_PREBUILT_MIRROR=https://gh-proxy.com/
```

2026 年 12 月 26 日从大陆各试了 46 次，GitHub 通了 35 次，这个镜像通了 45 次。它不是我们的，说不定哪天就没了；但它没法把文件换掉，下载完照样核对 SHA-256。PowerShell 里写成 `$env:PION_PREBUILT_MIRROR = "https://gh-proxy.com/"`。

都不行的话，用别的办法从[发布页](https://github.com/AFK-surf/pion-native/releases/tag/ffmpeg-bundled-9.0.3-9)把你的系统对应的压缩包拿过来，按完整地址放进一个文件夹。名字里是 `-full` 的，就是不写那一行时用的；`-full-text` 是 `text`，`-full-gpl` 是 `gpl`，`-slim` 是 `slim`。比如文件夹是 `/srv/mirror`：

```sh
mkdir -p /srv/mirror/github.com/AFK-surf/pion-native/releases/download/ffmpeg-bundled-9.0.3-9
cp ffmpeg-linux-x86_64-full.tar.xz /srv/mirror/github.com/AFK-surf/pion-native/releases/download/ffmpeg-bundled-9.0.3-9/
export PION_PREBUILT_MIRROR=file:///srv/mirror/
```

断点续传和 `PION_PREBUILT_MIRROR` 都需要 Pion 0.2.0 或更高版本。

### 用系统里的 FFmpeg

要在 Linux 上打开 `https` 地址、用 SRT，或者要用上面几份都没有的部分，就链接系统里的 FFmpeg，5.1 或更高版本。缺了哪样，错误信息也会这样告诉你。在你程序的 `pion.toml` 里加：

```toml
[link.dep.ffmpeg]
prebuilt = "none"
```

再把它装上；程序要在别的机器上运行，那台也要装：

| 系统 | 怎么装 |
| --- | --- |
| Linux | `apt install libavfilter-dev libavformat-dev libavcodec-dev libswscale-dev libswresample-dev`，或者 `apk add ffmpeg-dev` |
| macOS | `brew install ffmpeg` |
| Windows | 在 MSYS2 里运行 `pacman -S mingw-w64-ucrt-x86_64-ffmpeg`，配合 Pion 链接时用的 UCRT64 GCC；运行程序时，它的 `ucrt64/bin` 要在 `PATH` 里 |

有两种像素格式，要 FFmpeg 自己来转换时，需要更高的版本，也就是 `Filter` 或 `Transcoder` 里要缩放或换格式的时候：NV16 要 6.0，NV20 要 8.0。`Reader` 读它们的画面，5.1 就可以。

程序在 Linux 或 Windows 上还用了 [`ffmpeg_devices`](../ffmpeg_devices/README.zh.md)，也要加这两行：录制用的是系统里的 FFmpeg，一个程序里不能有两份。没加就链接不过，链接器的报错里有 `ERROR_two_ffmpegs_write__link_dep_ffmpeg__prebuilt_none`。

### 其他系统，和自己编的 FFmpeg

iOS、Android、Alpine 和其他处理器没有现成的 FFmpeg。程序的 `pion.toml` 里要像上面那样写 `prebuilt = "none"`，否则 `pionc` 会停在 `E_PREBUILT_SELECT`。[`bundled/`](bundled/README.md)（英文）能为 iOS 和 Android 编一份，也写明了还要加什么；名字里带 `-text` 的还能画字幕和文字，大约多 2.5 MB。系统目录总是最后才找，所以程序自带的那份优先。如果另一个依赖还是带进了主版本号不同的 FFmpeg，那么每次打开都会以 `Other(ffmpeg::LIBRARY_VERSION)` 失败，`message` 会说出是哪个库、两个版本各是多少。

### 许可证

这个包是 MIT 许可。不写那一行时带的 FFmpeg，还有 `slim`，是 LGPL 2.1 或更高版本：什么许可的程序都可以带着它发布，不开源的也行，只要[做到 LGPL 要求的几件事](bundled/README.md#what-a-program-that-ships-them-has-to-do)（英文），主要是写明用了它、带上 `licenses/`、让那几个库保持单独的文件。**`text` 按 LGPL 3 分发**，要做的事一样：它包含 FreeType，严格来说，FreeType 的许可证和 LGPL 2.1 不能放在一起（[详细说明，英文](bundled/README.md#text-and-subtitles)）。**`gpl` 是 GPL 2 或更高版本：带着它发布的程序，整个都得是 GPL，还要给出源码**（[详细说明，英文](bundled/README.md#x264-and-x265)）。系统里的 FFmpeg 如果带了 `libx264` 之类的部分，也是这样，Debian 和 Homebrew 的都是。`license()` 返回当前这份的许可证，对 `text` 它也返回「LGPL version 2.1 or later」，因为 FFmpeg 自己就是这样说的。

这些许可证都不管专利。H.264、H.265 和 AAC 在一些国家有专利，由系统来编码也一样（[详细说明，英文](bundled/README.md#patents-not-legal-advice)）。要拿去做生意，请先找人确认。
