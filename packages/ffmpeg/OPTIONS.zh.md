# `ffmpeg`、`ffprobe`、`ffplay` 的每个选项，在这里怎么写

[English](OPTIONS.md) · [说明](README.zh.md) · [所有类型和函数](API.md)（英文）

知道命令行里的选项，想找这里的写法，就查这张表。FFmpeg 5.1、7.1、9.0 里，这三个程序自己的选项全在，以 `ffmpeg -h long` 列出来的为准。某个编码器、封装格式或滤镜自己的选项（`-crf`、`-movflags`、`scale=...`）不在表里，因为写法不变：`("crf", "20")` 写进 `options`，滤镜那串字原样写进 `filter`。截一段、拼接、把字幕画进画面这样的整条命令，在[会用命令行的，照这张表写](README.zh.md#会用命令行的照这张表写)。

| 状态 | 意思 |
| --- | --- |
| 能，比过 | 命令和这里的写法都跑过，结果一样：每个数据包、每个时间、文件对各路流的说明都一样。有差别的，表里直接写差在哪 |
| 能 | 照表里写就行，但没有和命令比过 |
| 原样传 | 这是 FFmpeg 库自己的选项，写进 `options` |
| 用不着 | 本来就是这样，或者只有敲命令时才有意义 |
| 还不能（值得做） | 现在做不到，以后会做 |
| 还不能（先不做） | 现在做不到，用的人很少。你需要的话，告诉我们 |

表里的写法都出自[同一个程序](e2e/options/src/main.pion)，每段上面写着对应的命令；[这个脚本](e2e/options/compare.sh)把两边都跑一遍再比较，最近一次用的是 FFmpeg 7.1.6。`options` 有三个地方可以写：编码器的写在 `VideoConfig` 和 `AudioConfig` 里，封装格式的写在 `WriterConfig` 里。

## `ffmpeg`

### 进、出、时间

| 选项 | 干什么 | 我们怎么写 | 状态 |
| --- | --- | --- | --- |
| `-f` | 指明是哪种格式，不让它自己猜 | 出的：[`WriterConfig`](API.md#writerconfig) 里 `format: "matroska"`。进的：[`Clip`](API.md#clip) 里 `input: Some(ffmpeg::raw_video("yuv420p", 640, 360, 25))` | 能，比过 |
| `-ss` | 从这个时间开始 | `ffmpeg::transcode("in.mp4", "out.mp4", start_us=1500000L)` | 能，比过 |
| `-t` | 只要这么长 | `ffmpeg::transcode("in.mp4", "out.mp4", end_us=Some(2000000L))`；结束时间从片头算起，所以是「开始 + 长度」 | 能，比过 |
| `-to` | 到这个时间为止 | `ffmpeg::transcode("in.mp4", "out.mp4", start_us=1000000L, end_us=Some(3000000L))` | 能，比过 |
| `-sseof` | 从离结尾这么远的地方开始 | `ffmpeg::transcode("in.mp4", "out.mp4", start_us=length - 1500000L)`，长度用 [`probe`](API.md#probe) 问 | 能，比过 |
| `-accurate_seek` | 从那一帧开始（默认）；`-noaccurate_seek` 是从前一个关键帧开始 | 一直是准的。要前一个关键帧：`start_us` 用 [`keyframe_before`](API.md#keyframe_before) 问出来 | 能，比过，有差别：命令又把前 8 帧丢了 |
| `-seek_timestamp` | `-ss` 按文件自己的时钟算，不从片头算起 | `start_us` 减去 [`PacketReader::clock_us`](API.md#packetreaderclock_us)：文件开头时它自己的时钟 | 能，比过 |
| `-stream_loop` | 把输入重复几遍 | `ffmpeg::remux("out.mp4", [c, c, c])`，同一段写几次；要编码就用 `concat` 滤镜接 | 能，比过，有差别：每遍之间少约 0.02 秒 |
| `-itsoffset` | 把一路输入整体往后（往前）挪 | `ffmpeg::Track::{ ..ffmpeg::track("music.mp3"), offset_us: 500000L }`；要编码就用滤镜 `adelay`、`setpts` | 能，比过 |
| `-itsscale` | 把输入的时间拉长、压短 | 不编码：[`remux`](API.md#remux) 里写 `bsf=[("v", "setts=pts=2*PTS:dts=2*DTS:duration=2*DURATION")]`；要编码：`filter="setpts=2*PTS"` | 能，比过，有差别：末帧多 33 毫秒 |
| `-shortest` | 最短的一路结束就结束 | 不编码：`tracks` 自己就跟着片子结束。要编码：别的几路的 `end_us` 用 [`probe`](API.md#probe) 问出来 | 能，比过，有差别：声音多一个包 |
| `-shortest_buf_duration` 7.1 起 | `-shortest` 最多在内存里等多长 | 不用等，长度事先就知道 | 用不着 |
| `-fs` | 文件到这么大就停 | 在 [`Transcoder::step`](API.md#transcoderstep) 的循环里：`if p.bytes_written > 200000L`，就 `t.stop()?` | 能，比过，有差别：晚停两帧 |
| `-frames` | 出这么多帧就停 | `end_us=Some(1000000L)`：每秒 30 帧，就是 30 帧。只要一帧：[`picture_at`](API.md#picture_at) | 能，比过，有差别：声音长 2 毫秒 |
| `-vframes` | 同 `-frames:v` | 同 `-frames` | 能，比过，有差别：声音长 2 毫秒 |
| `-aframes` | 同 `-frames:a`：声音的包数 | `audio_filter="atrim=end_sample=51200"`：按采样数，AAC 一包 1024 个 | 能，比过 |
| `-re` | 按正常速度读，不抢跑 | 循环里看 `copied_us`，到点了再调 [`step`](API.md#remuxerstep) | 能 |
| `-readrate` | 同上，换个倍速 | 同 `-re`，把过去的时间乘上倍速 | 能 |
| `-readrate_initial_burst` 7.1 起 | 开头先一口气读这么多秒 | 同 `-re`，加上这几秒 | 能 |
| `-readrate_catchup` 9.0 起 | 落后了用多快追上来 | 同 `-re`；落后了就不等 | 能 |
| `-copyts` | 保留输入原来的时间，不从 0 开始 | [`WriterConfig`](API.md#writerconfig) 里 `options: [("output_ts_offset", "1")]`，单位是秒：在输入里从哪开始就写多少 | 能，比过 |
| `-start_at_zero` | 配合 `-copyts`：还是从 0 开始 | 本来就是 | 用不着 |
| `-isync` | 让一路输入按另一路的时钟对齐 | 两个各有时钟的文件（MPEG-TS）：用两边的 `clock_us` 算出 [`Track`](API.md#track) 的 `offset_us` | 还不能（先不做） |

### 要哪几路

| 选项 | 干什么 | 我们怎么写 | 状态 |
| --- | --- | --- | --- |
| `-map` | 选输出要哪几路 | `transcode` 和 [`output`](API.md#output) 里 `map=["0:v", "1:a"]`；不编码时用 [`remux`](API.md#remux) 的 `streams` | 能，比过 |
| `-vn` | 不要画面 | `ffmpeg::transcode("in.mp4", "out.m4a", map=["0:a"])` | 能，比过 |
| `-an` | 不要声音 | `ffmpeg::transcode("in.mp4", "out.mp4", map=["0:v"])` | 能，比过 |
| `-sn` | 不要字幕 | 写出要的就行：`map=["0:v", "0:a:0"]` | 能，比过 |
| `-dn` | 不要其他数据流 | 默认不带，除非设 `copy_unknown=true` 或在 [`Streams::Only`](API.md#streams) 里点名 | 用不着 |
| `-ignore_unknown` | 跳过不认识的流 | 默认跳过，除非设 `copy_unknown=true` | 用不着 |
| `-copy_unknown` | 把不认识的流也原样带上 | `ffmpeg::remux("out.mov", [ffmpeg::clip("data.mov")], copy_unknown=true)`（指定某条流则用 `streams=ffmpeg::Streams::Only([0, 1])`） | 能，比过 |
| `-dcodec` | 数据流的 `-c` | 直拷同 `-copy_unknown`（[`remux`](API.md#remux) 里用 `copy_unknown=true` 或 `streams=ffmpeg::Streams::Only([0, 1])`）；[`PacketReader`](API.md#packetreader) 能读出里面的字节 | 能，比过 |
| `-dframes` | 数据流的 `-frames` | `ffmpeg::Clip::{ ..ffmpeg::clip("data.mov"), end_us: Some(1000000L) }` 配 [`remux`](API.md#remux) 的 `copy_unknown=true`（按时间截，不是按包数） | 能 |
| `-discard` | 让它读的时候就丢掉一部分帧，比如只留关键帧 | 只有 [`Reader`](API.md#readerset_video_discard) 有，而且只能丢没人参考的帧 | 还不能（先不做） |
| `-program` | 在传输流里编出一个节目 | 所有流都在同一个节目里 | 还不能（先不做） |
| `-stream_group` 7.1 起 | 把几路流编成一组（拼图、分层的声音） | 只有 HEIF 拼图和 IAMF 用得到 | 还不能（先不做） |
| `-streamid` | 指定流在文件里的编号（MPEG-TS 的 PID） | [`WriterConfig`](API.md#writerconfig) 里 `options: [("mpegts_start_pid", "300")]`：第一路是 300，往后 301、302 | 能，比过 |
| `-recast_media` | 让另一类的解码器去解这路流 | 几乎用不到 | 还不能（先不做） |

### 编码器和画质

| 选项 | 干什么 | 我们怎么写 | 状态 |
| --- | --- | --- | --- |
| `-c` | 指定编码器，或者 `copy`；写在 `-i` 前是指定解码器 | [`VideoConfig`](API.md#videoconfig)、[`AudioConfig`](API.md#audioconfig) 里 `encoder: "libx264"`，也可以写 `"copy"`；全都不编码就 `ffmpeg::remux("out.mkv", [ffmpeg::clip("in.mp4")])`；写在 `-i` 前：[`Input`](API.md#input) 里 `input(decoders=[("v", "h264"), ("a", "aac")])` | 能，比过 |
| `-codec` | 同 `-c` | 同 `-c` | 能，比过 |
| `-vcodec` | 同 `-c:v` | [`VideoConfig`](API.md#videoconfig) 里 `encoder: "libx265"` | 能，比过 |
| `-acodec` | 同 `-c:a` | [`AudioConfig`](API.md#audioconfig) 里 `encoder: "libmp3lame"` | 能，比过 |
| `-scodec` | 同 `-c:s` | [`SubtitlesConfig`](API.md#subtitlesconfig) 里 `encoder: "webvtt"`，字幕用 [`read_subtitles`](API.md#read_subtitles) 读 | 能，比过 |
| `-b` | 码率 | [`VideoConfig`](API.md#videoconfig) 里 `bit_rate: 500000L` | 能，比过 |
| `-ab` | 同 `-b:a` | [`AudioConfig`](API.md#audioconfig) 里 `bit_rate: 96000L` | 能，比过 |
| `-q` | 按固定质量编，不定码率 | [`VideoConfig`](API.md#videoconfig) 里 `options: [("flags", "+qscale"), ("global_quality", "354")]`：一档是 118，这就是 `-q:v 3`。x264、x265 用 `crf` | 原样传 |
| `-qscale` | 同 `-q` | 同 `-q` | 原样传 |
| `-aq` | 同 `-q:a` | 同 `-q`，写进 [`AudioConfig`](API.md#audioconfig) 的 `options` | 原样传 |
| `-profile` | 编码的 profile（档次） | [`VideoConfig`](API.md#videoconfig) 里 `options: [("profile", "baseline")]` | 原样传 |
| `-pass` | 两遍编码 | 先 `ffmpeg::measure("in.mp4", "two.log", video)`，再用同一个 `video` 加上 `measured: "two.log"` | 能，比过 |
| `-passlogfile` | 第一遍的统计放在哪 | [`measure`](API.md#measure) 的第二个参数 | 能，比过 |
| `-force_key_frames` | 在指定的时间放关键帧 | [`VideoConfig`](API.md#videoconfig) 里 `keyframes` 配 [`Keyframes`](API.md#keyframes-2)：`Keyframes::Every`、`Keyframes::At([1000000L, 2500000L])` 或 `Keyframes::Source` | 能，比过 |
| `-rc_override` | 某几段单独定质量 | 分段编，再用 [`remux`](API.md#remux) 接起来 | 还不能（先不做） |
| `-intra_matrix` | MPEG-2、MPEG-4 换一张量化表 | 几乎用不到 | 还不能（先不做） |
| `-inter_matrix` | 同上，给参考帧用的 | 几乎用不到 | 还不能（先不做） |
| `-chroma_intra_matrix` | 同上，给颜色用的 | 几乎用不到 | 还不能（先不做） |
| `-bits_per_raw_sample` | 一个采样里有效的位数 | [`VideoConfig`](API.md#videoconfig) 里 `options: [("bits_per_raw_sample", "24")]` | 原样传 |
| `-pre` | 从预设文件里读编码器的选项 | 把文件里写的写成 `options`；x264、x265 自己的预设是 `("preset", "slow")` | 原样传 |
| `-vpre` | 同上，画面的 | 同 `-pre` | 原样传 |
| `-apre` | 同上，声音的 | 同 `-pre` | 原样传 |
| `-spre` | 同上，字幕的 | 同 `-pre` | 原样传 |
| `-fpre` | 同上，直接给文件路径 | 同 `-pre` | 原样传 |
| `-target` | 一次设好 DVD、VCD、DV 要的全部参数 | 一项项写出来：[例子里的 `-target`](e2e/options/src/main.pion) 是 `pal-dvd` 的 | 能，比过 |
| `-bitexact` | 不写进会随版本变的东西 | 封装写 `("fflags", "+bitexact")`，每个编码器写 `("flags", "+bitexact")` | 原样传 |

### 画面

| 选项 | 干什么 | 我们怎么写 | 状态 |
| --- | --- | --- | --- |
| `-r` | 每秒几帧；写在 `-i` 前是说输入按几帧算 | `video=Some(ffmpeg::video_config(fps=10))`；输入的用 `filter="settb=1/60,setpts=N"` | 能，比过 |
| `-fpsmax` | 每秒最多几帧 | 先用 [`probe`](API.md#probe) 问：`let fps = if film.fps_num > 24 * film.fps_den { 24 } else { 0 }` | 能，比过 |
| `-fps_mode` | 帧的时间匀着来，还是照原样 | 默认匀着来。照原样：[`VideoConfig`](API.md#videoconfig) 里 `variable_rate: true` | 能，比过，有差别：命令把时间凑到帧率的整数倍，我们不凑 |
| `-vsync` 到 7.1 | `-fps_mode` 的旧名字 | 同 `-fps_mode` | 能，比过，有差别：命令把时间凑到帧率的整数倍，我们不凑 |
| `-frame_drop_threshold` | 晚多少就丢掉这一帧 | 只有默认值 | 还不能（先不做） |
| `-force_fps` | 编码器没列出的帧率也硬用 | 取编码器支持的最接近的一个 | 还不能（先不做） |
| `-s` 只有 5.1 | 尺寸 | `video=Some(ffmpeg::video_config(width=320, height=180))`；只写一个就保持比例 | 能，比过 |
| `-aspect` | 播放时的宽高比 | `filter="setdar=4/3"` | 能，比过 |
| `-pix_fmt` | 像素格式 | [`VideoConfig`](API.md#videoconfig) 里 `pixel_format: "yuv422p"` | 能，比过 |
| `-vf` | 画面的滤镜 | `ffmpeg::transcode("in.mp4", "out.mp4", filter="hflip")` | 能，比过 |
| `-top` 到 7.1 | 隔行画面先放哪一场 | `filter="setfield=tff"` | 能，比过 |
| `-autorotate` | 手机竖拍的自动转正（默认开） | 编码时一直会转。不想转：[`Reader`](API.md#readeropen) 不写 `upright` | 能，比过 |
| `-autoscale` | 画面中途变尺寸时，都缩成第一帧那么大（默认开） | 一直会缩，关不掉 | 还不能（先不做） |
| `-apply_cropping` 7.1 起 | 按文件说的裁掉不显示的边（默认开） | 一直会裁，关不掉 | 还不能（先不做） |
| `-display_rotation` 7.1 起 | 不重编，只改「播放时转多少度」 | [`remux`](API.md#remux) / [`Remuxer`](API.md#remuxercreate) 或 copy [`VideoConfig`](API.md#videoconfig) 的 `rotation`（顺时针，只收 0、90、180、270；`-display_rotation 90` → `Some(270)`）；未传的那项保持原片值（MP4、MOV、M4V、3GP、Matroska、WebM） | 能，比过 |
| `-display_hflip` 7.1 起 | 同上，左右翻 | [`remux`](API.md#remux) / [`Remuxer`](API.md#remuxercreate) 或 copy [`VideoConfig`](API.md#videoconfig) 传 `mirrored=Some(true), rotation=Some(0)`（未传另一项时保持原片值） | 能，比过 |
| `-display_vflip` 7.1 起 | 同上，上下翻 | [`remux`](API.md#remux) / [`Remuxer`](API.md#remuxercreate) 或 copy [`VideoConfig`](API.md#videoconfig) 传 `mirrored=Some(true), rotation=Some(180)`（未传另一项时保持原片值） | 能，比过 |
| `-mastering_display` 9.0 起 | HDR 片子是在什么屏幕上调的 | 本来就跟着走。要改：[`Writer`](API.md#writeropen) 的 `VideoConfig` 里 `light` | 能，比过 |
| `-content_light` 9.0 起 | HDR 片子最亮有多亮 | 同 `-mastering_display` | 能，比过 |

### 声音

| 选项 | 干什么 | 我们怎么写 | 状态 |
| --- | --- | --- | --- |
| `-ar` | 采样率 | `audio=Some(ffmpeg::audio_config(sample_rate=22050, channels=1))` | 能，比过 |
| `-ac` | 声道数 | 同上的 `channels` | 能，比过 |
| `-af` | 声音的滤镜 | `ffmpeg::transcode("in.mp4", "out.mp4", audio_filter="atempo=1.25")` | 能，比过 |
| `-vol` 只有 5.1 | 音量，256 是原样 | `audio_filter="volume=0.5"` | 能，比过 |
| `-sample_fmt` | 采样格式 | `audio_filter="aformat=sample_fmts=s32"` | 能，比过 |
| `-channel_layout` | 声道布局 | `audio_filter="aformat=channel_layouts=stereo"` | 能，比过 |
| `-ch_layout` | 同上 | 同 `-channel_layout` | 能，比过 |
| `-map_channel` 只有 5.1 | 单拿某几个声道 | `audio_filter="pan=mono\|c0=c1"` | 能，比过 |
| `-async` 只有 5.1 | 声音断了的地方补上，不让它跑偏 | `audio_filter="aresample=async=1"` | 能，比过 |
| `-adrift_threshold` 到 7.1 | 以前配合 `-async`，现在什么也不做 | FFmpeg 9.0 已经删了 | 用不着 |
| `-apad` | 声音短了，后面补静音补到画面结束 | `audio_filter="apad=whole_dur=4"`，长度用 [`probe`](API.md#probe) 问 | 能，比过 |
| `-guess_layout_max` | 声道布局没写时，最多猜到几个声道 | 没有文件头的数据，用 [`raw_audio`](API.md#raw_audio) 的 `layout` 说清楚 | 还不能（先不做） |

### 标签、章节和标记

| 选项 | 干什么 | 我们怎么写 | 状态 |
| --- | --- | --- | --- |
| `-metadata` | 写标签：整个文件的，或者某一路的 | [`Metadata`](API.md#metadata) 里 `tags: [("title", "Walk")]`，[`AudioConfig`](API.md#audioconfig) 里 `tags: [("language", "fra")]` | 能，比过 |
| `-map_metadata` | 标签从另一个文件拿，或者一个都不要 | 都不要：[`Output`](API.md#output) 里 `keep_metadata: false`。用另一个文件的：`ffmpeg::Metadata::{ tags: b.tags, chapters: b.chapters, cover: None }` | 能，比过，有差别：流的语言标签还在 |
| `-map_chapters` | 章节也一样 | 同一个 [`Metadata`](API.md#metadata) 的 `chapters` | 能，比过 |
| `-timestamp` | 写拍摄时间 | `tags: [("creation_time", "2026-01-02T03:04:05Z")]` | 能，比过 |
| `-timecode` | 定第一帧的时间码 | `tags: [("timecode", "01:00:00:00")]` | 能，比过 |
| `-disposition` | 给一路做标记：默认、强制、评论 | `dispositions=[("a:0", "default"), ("a:1", "comment")]` | 能，比过 |
| `-attach` | 把一个文件放进去，一般是字体 | `attachments=[font]`，用 [`attachment`](API.md#attachment-1) 做 | 能，比过 |
| `-dump_attachment` | 把放进去的文件取出来 | `ffmpeg::read_attachment(source, a.index)?` | 能，比过 |

### 滤镜

| 选项 | 干什么 | 我们怎么写 | 状态 |
| --- | --- | --- | --- |
| `-filter` | 给某一路加滤镜 | 同 `-vf` 和 `-af` | 能，比过 |
| `-filter_complex` | 多进多出的滤镜 | [`Transcoder::open`](API.md#transcoderopen) 里 `graph="[0:v][1:v]hstack[v]"` | 能，比过 |
| `-lavfi` | 同上 | 同 `-filter_complex` | 能，比过 |
| `-filter_complex_script` 到 7.1 | 同上，从文件里读 | `graph` 就是一段文字，程序自己从文件里读 | 能 |
| `-filter_script` 到 7.1 | `-filter`，从文件里读 | `filter` 就是一段文字，程序自己从文件里读 | 能，比过 |
| `-filter_threads` | 滤镜最多用几个线程 | [`WriterConfig`](API.md#writerconfig) 的 `threads`，编码器也用它 | 能 |
| `-filter_complex_threads` | `-filter_complex` 用几个线程 | [`Transcoder::open`](API.md#transcoderopen) 的 `threads`，解码器也用它 | 能 |
| `-reinit_filter` | 画面中途变尺寸时，滤镜重新来过（默认开） | 一直会，输出的尺寸不变；关不掉 | 还不能（先不做） |
| `-drop_changed` 9.0 起 | 变了尺寸的画面直接丢掉 | 会缩成一开始的尺寸 | 还不能（先不做） |
| `-auto_conversion_filters` | 滤镜之间自动转格式（默认开） | 本来就会 | 用不着 |
| `-filter_buffered_frames` 9.0 起 | 滤镜里最多攒多少帧 | 已经有上限 | 用不着 |

### 显卡

| 选项 | 干什么 | 我们怎么写 | 状态 |
| --- | --- | --- | --- |
| `-hwaccel` | 用显卡解码 | [`ReadOptions`](API.md#readoptions)、[`Clip`](API.md#clip) 或 [`transcode`](API.md#transcode) 里写 `hardware: ffmpeg::Hardware::Auto` | 能 |
| `-hwaccels` | 列出这份 FFmpeg 认识哪几种 | `ffmpeg::hwaccels()`；自带的那份，有 NVIDIA 显卡时才列 `cuda` | 能，比过 |
| `-hwaccel_device` | 用哪张显卡解码 | 用系统排第一的那张 | 还不能（先不做） |
| `-hwaccel_output_format` | 画面留在显存里 | 给播放器显示：[`ReadOptions`](API.md#readoptions) 的 `surfaces` 加 [`Reader::read_decoded`](API.md#readerread_decoded)（macOS、iOS）。转码时在 [`Clip`](API.md#clip) 或 [`transcode`](API.md#transcode) 里写 `hardware: ffmpeg::Hardware::Auto`，解码器和编码器在同一张卡上且无用户滤镜或色彩转换时自动显存直通；[`Transcoder::hardware`](API.md#transcoderhardware) 返回 `decode`、`scale`、`encode`、`zero_copy` | 能 |
| `-init_hw_device` | 打开一张显卡，给解码、滤镜和编码一起用 | [`Transcoder`](API.md#transcoder) 开 `hardware: ffmpeg::Hardware::Auto` 时自动共享同一设备（用默认那张，选不了） | 能 |
| `-filter_hw_device` | 滤镜用其中哪一张 | 同 `-init_hw_device`：色彩一致时自动在显存内缩放（`scale_cuda`、`scale_vaapi`），有用户滤镜或色彩变化时取回内存 | 能 |
| `-vaapi_device` | VAAPI 用哪张显卡 | 用系统排第一的那张 | 还不能（先不做） |
| `-qsv_device` | Quick Sync 用哪张显卡 | 用系统排第一的那张 | 还不能（先不做） |

### 封装和数据包

| 选项 | 干什么 | 我们怎么写 | 状态 |
| --- | --- | --- | --- |
| `-bsf` | 不重编，直接改数据包 | [`remux`](API.md#remux) 里 `bsf=[("v", "h264_metadata=level=4.2")]`；重编的流不行 | 能，比过 |
| `-vbsf` 只有 5.1 | `-bsf:v` 的旧名字 | 同 `-bsf` | 能 |
| `-absf` 只有 5.1 | `-bsf:a` 的旧名字 | 同 `-bsf` | 能 |
| `-tag` | 改文件里标明编码的四个字母 | [`remux`](API.md#remux) 里 `codec_tags=[("v", "DIVX")]`，或 [`WriterConfig`](API.md#writerconfig) 的 `codec_tags` | 能，比过 |
| `-vtag` | 画面的 | 同 `-tag` | 能 |
| `-atag` | 声音的 | 同 `-tag` | 能 |
| `-stag` | 字幕的 | 同 `-tag` | 能 |
| `-muxdelay` | MPEG 流里，数据包最多提前多久到 | [`WriterConfig`](API.md#writerconfig) 里 `options: [("max_delay", "200000")]`，单位是微秒 | 原样传 |
| `-muxpreload` | MPEG 节目流比第一帧早开始多久 | [`WriterConfig`](API.md#writerconfig) 里 `options: [("preload", "100000")]`，单位是微秒 | 原样传 |
| `-time_base` | 文件里用什么单位记时间 | MP4 和 MOV：[`WriterConfig`](API.md#writerconfig) 里 `options: [("video_track_timescale", "90000")]`；别的格式自己定 | 能，比过 |
| `-enc_time_base` | 编码器用什么单位记时间 | 跟着帧率走 | 还不能（先不做） |
| `-copytb` | 不重编时沿用哪个单位 | 用封装格式合适的那个 | 还不能（先不做） |
| `-copyinkf` | 第一个关键帧之前的画面也复制 | 不会：播放器放不出来 | 还不能（先不做） |
| `-copypriorss` | 开始时间之前的也复制 | 从开始时间前面那个关键帧起，不会更早 | 还不能（先不做） |
| `-dts_delta_threshold` | 时间跳多大，才算时钟重置了 | 按格式自己判断 | 还不能（先不做） |
| `-dts_error_threshold` | 时间跳多大，才算写错了 | 同 `-dts_delta_threshold` | 还不能（先不做） |
| `-sdp_file` | 写出 RTP 接收方要的描述文件 | RTP 里发的是 MPEG-TS，不用它 | 还不能（先不做） |
| `-find_stream_info` | 文件头没说的，去数据里找（默认开） | 本来就会；看多远用 [`input`](API.md#input-1) 的 `probesize`、`analyzeduration` 定 | 用不着 |
| `-thread_queue_size` | 线程之间最多攒多少个包 | 自己会定 | 用不着 |
| `-max_muxing_queue_size` | 等每一路都开始之前，最多攒多少个包 | 自己会定 | 用不着 |
| `-muxing_queue_data_threshold` | 攒到多少字节才算上面那个上限 | 自己会定 | 用不着 |

### 字幕

| 选项 | 干什么 | 我们怎么写 | 状态 |
| --- | --- | --- | --- |
| `-fix_sub_duration` | 下一条字幕出来时，上一条就收掉 | 文字字幕：在 `read_subtitles` 和 `write_subtitles` 之间改每条 [`Cue`](API.md#cue) 的 `end_us` | 还不能（先不做） |
| `-fix_sub_duration_heartbeat` 7.1 起 | 直播时，每到关键帧也收一次 | 同 `-fix_sub_duration` | 还不能（先不做） |
| `-canvas_size` | 图片字幕按多大的画面来摆 | 从流里读；流里没写就报 `NO_CANVAS` | 还不能（先不做） |

### 运行的时候

| 选项 | 干什么 | 我们怎么写 | 状态 |
| --- | --- | --- | --- |
| `-stats` | 显示进度 | 每次 [`Transcoder::step`](API.md#transcoderstep) 返回的 `copied_us`、`total_us` | 能 |
| `-stats_period` | 多久显示一次 | [`Transcoder::step`](API.md#transcoderstep) 的 `budget_ms` | 能 |
| `-progress` | 给程序看的进度 | 同 `-stats` | 能 |
| `-xerror` | 一出错就停 | `transcode` 遇到第一处坏数据就停 | 能，比过 |
| `-max_error_rate` | 坏多少才算失败 | 每坏一处，[`Transcoder::step`](API.md#transcoderstep) 都会说，程序自己数 | 能 |
| `-abort_on` | 什么都没写出来就算失败 | 本来就会：`COPY_EMPTY` | 能，比过 |
| `-y` | 有同名文件就覆盖 | 本来就会，而且等新文件写完才换 | 用不着 |
| `-n` | 有同名文件就不写 | 程序自己先看一眼 | 用不着 |
| `-stdin` | 听键盘（默认开） | 从来不听 | 用不着 |
| `-timelimit` | 处理器用了这么久就退出 | 随时可以 `close` 或 `stop` | 用不着 |
| `-benchmark` | 显示花了多少时间和内存 | 程序自己量 | 用不着 |
| `-benchmark_all` | 每一步都量 | 程序自己量 | 用不着 |
| `-debug_ts` | 显示每个包一路上的时间 | 改 FFmpeg 自己时才用 | 用不着 |
| `-dump` | 显示输入的每个包 | 用 [`PacketReader`](API.md#packetreader)：`while packets.next()? is Some(p)` | 能 |
| `-hex` | 连里面的字节一起 | `ffmpeg::PacketReader::open(film, stream=Some(0), data=true)?` | 能 |
| `-psnr` 只有 5.1 | 算新旧画面差多少（PSNR） | 两部片子一起过滤镜 `psnr`，用 [`Filter::note`](API.md#filternote) 读 | 能 |
| `-vstats` | 把每帧编码后的大小和画质写进文件 | 大小：读新片子每个 [`PacketInfo`](API.md#packetinfo) 的 `size` | 还不能（先不做） |
| `-vstats_file` | 写进哪个文件 | 同 `-vstats` | 还不能（先不做） |
| `-vstats_version` | 写成哪种样子 | 同 `-vstats` | 还不能（先不做） |
| `-stats_enc_pre` 7.1 起 | 把进编码器的每一帧记进文件 | 时间：用 [`FrameReader`](API.md#framereader) 读片子 | 还不能（先不做） |
| `-stats_enc_post` 7.1 起 | 记编码器出来的每个包 | 同 `-vstats` | 还不能（先不做） |
| `-stats_mux_pre` 7.1 起 | 记写进文件的每个包 | 同 `-vstats` | 还不能（先不做） |
| `-stats_enc_pre_fmt` 7.1 起 | 写成哪种样子 | 同 `-stats_enc_pre` | 还不能（先不做） |
| `-stats_enc_post_fmt` 7.1 起 | 写成哪种样子 | 同 `-vstats` | 还不能（先不做） |
| `-stats_mux_pre_fmt` 7.1 起 | 写成哪种样子 | 同 `-vstats` | 还不能（先不做） |
| `-qphist` 到 7.1 | 以前有用，现在什么也不做 | FFmpeg 9.0 已经删了 | 用不着 |
| `-print_graphs` 9.0 起 | 显示解码、滤镜、编码是怎么接的 | 本来就是程序自己接的 | 用不着 |
| `-print_graphs_file` 9.0 起 | 写进文件 | 同 `-print_graphs` | 用不着 |
| `-print_graphs_format` 9.0 起 | 写成哪种样子 | 同 `-print_graphs` | 用不着 |

## 三个程序都有的：`ffmpeg`、`ffprobe`、`ffplay`

### 这份 FFmpeg 会什么

| 选项 | 干什么 | 我们怎么写 | 状态 |
| --- | --- | --- | --- |
| `-version` | 是哪个版本 | `ffmpeg::version()` | 能，比过 |
| `-L` | 它的许可证 | `ffmpeg::license()` | 能 |
| `-license` 9.0 起 | 同上 | 同 `-L` | 能 |
| `-encoders` | 列出编码器 | 按名字问：`ffmpeg::has_encoder("aac")` | 能，比过 |
| `-decoders` | 列出解码器 | 按名字问：`ffmpeg::has_decoder("aac")` | 能，比过 |
| `-codecs` | 两样都列 | 同 `-encoders` 和 `-decoders` | 能，比过 |
| `-bsfs` | 列出改数据包的滤镜 | 按名字问：`ffmpeg::has_bsf("h264_metadata")` | 能，比过 |
| `-protocols` | 列出能用的网络协议 | 按名字问：`ffmpeg::has_protocol("https")` | 能，比过 |
| `-formats` | 列出封装格式 | `ffmpeg::demuxers()` 和 `ffmpeg::muxers()` | 能，比过 |
| `-muxers` | 能写哪些 | `ffmpeg::muxers()` | 能，比过 |
| `-demuxers` | 能读哪些 | `ffmpeg::demuxers()` | 能，比过 |
| `-filters` | 列出滤镜 | `ffmpeg::filters()` | 能，比过 |
| `-pix_fmts` | 列出像素格式 | `ffmpeg::pixel_formats()` | 能，比过 |
| `-sample_fmts` | 列出采样格式 | `ffmpeg::sample_formats()` | 能，比过 |
| `-layouts` | 列出声道布局 | `ffmpeg::channel_layouts()` | 能，比过 |
| `-dispositions` | 列出 `-disposition` 能用的标记 | 写在 [`Remuxer::create`](API.md#remuxercreate) 的说明里 | 还不能（先不做） |
| `-colors` | 列出滤镜能用的颜色名 | 颜色可以写成数字：`color=0x336699` | 还不能（先不做） |
| `-devices` | 列出能从哪几类设备录 | 摄像头、话筒和屏幕：[`ffmpeg_devices`](../ffmpeg_devices/README.zh.md) | 能 |
| `-sources` | 列出能录的设备 | `ffmpeg_devices` 的 [`list`](../ffmpeg_devices/API.md#list) | 能 |
| `-sinks` | 列出能放声音的设备 | [`audio_out`](../audio_out/README.zh.md) 用系统里选定的那个 | 还不能（先不做） |

### 帮助和提示

| 选项 | 干什么 | 我们怎么写 | 状态 |
| --- | --- | --- | --- |
| `-loglevel` | FFmpeg 说多少话 | [`set_log_level`](API.md#set_log_level)；默认什么都不说 | 能 |
| `-v` | 同上 | 同 `-loglevel` | 能 |
| `-report` | 把说的话都写进文件 | 出错的原因都在 `message()` 里 | 用不着 |
| `-hide_banner` | 开头不打印版本信息 | 本来就不打印 | 用不着 |
| `-h` | 显示帮助 | [API.md](API.md) | 用不着 |
| `-?` | 同上 | 同 `-h` | 用不着 |
| `-help` | 同上 | 同 `-h` | 用不着 |
| `--help` | 同上 | 同 `-h` | 用不着 |
| `-buildconf` | FFmpeg 是用哪些设置编的 | 我们这份见 [bundled/README.md](bundled/README.md#what-is-in-it)（英文） | 用不着 |
| `-max_alloc` | 一次最多要多少内存 | 画面、文字、附件各有各的上限 | 用不着 |
| `-cpuflags` | 用处理器的哪些指令 | 测 FFmpeg 自己时才用 | 用不着 |
| `-cpucount` | 当作有几个处理器核 | 用几个线程由 `threads` 定 | 用不着 |

## `ffprobe`：看文件里有什么

| 选项 | 干什么 | 我们怎么写 | 状态 |
| --- | --- | --- | --- |
| `-i` | 看哪个文件 | [`probe`](API.md#probe)；网址用 [`Reader::open_url`](API.md#readeropen_url)，再 [`Reader::info`](API.md#readerinfo) | 能 |
| `-f` | 指明是哪种格式，不让它自己猜 | [`ReadOptions`](API.md#readoptions) 里写 `input: Some(ffmpeg::raw_video("yuv420p", 640, 360, 25))`，别的格式用 [`input`](API.md#input-1) 写名字；再 [`Reader::open`](API.md#readeropen)、[`Reader::info`](API.md#readerinfo) | 能，比过 |
| `-c` 9.0 起 | 用哪个解码器看每一帧 | 用这种编码默认的那个 | 还不能（先不做） |
| `-codec` 9.0 起 | 同上 | 同 `-c` | 还不能（先不做） |
| `-select_streams` | 只看这几路 | [`PacketReader::open`](API.md#packetreaderopen) 和 [`FrameReader::open`](API.md#framereaderopen) 的 `stream` | 能，比过 |
| `-read_intervals` | 只看从哪到哪 | 同样两个的 `start_us` 和 `end_us` | 能，比过，有差别：结尾多两个 B 帧 |
| `-show_format` | 格式、时长、码率、标签 | `probe` 返回的 [`MediaInfo`](API.md#mediainfo) | 能，比过 |
| `-show_streams` | 每一路的信息 | 里面的 `streams`：[`StreamInfo`](API.md#streaminfo) | 能，比过 |
| `-show_chapters` | 章节 | 里面的 `chapters` | 能，比过 |
| `-show_programs` | 传输流里的节目 | 里面的 `programs`：[`ProgramInfo`](API.md#programinfo) | 能，比过 |
| `-show_stream_groups` 7.1 起 | 编成一组的流（拼图、分层的声音） | 只有 HEIF 拼图和 IAMF 用得到 | 还不能（先不做） |
| `-show_packets` | 每个包：时间、大小、是不是关键帧 | 用 [`PacketReader`](API.md#packetreader)：`while packets.next()? is Some(p)` | 能，比过 |
| `-show_frames` | 解码后的每一帧画面和声音 | [`FrameReader`](API.md#framereader)，每帧给一个 [`FrameInfo`](API.md#frameinfo) | 能，比过 |
| `-analyze_frames` 9.0 起 | 解几帧，多说一点流的情况（有没有隐藏字幕、胶片颗粒） | [`FrameReader`](API.md#framereader) 前几帧的 `side_data` | 能 |
| `-show_data` | 每个包的字节 | `ffmpeg::PacketReader::open(film, stream=Some(0), data=true)?`；编码器文件头：[`PacketReader::codec_data`](API.md#packetreadercodec_data) | 能，比过 |
| `-show_data_hash` | 这些字节的校验值 | 程序拿到字节自己算 | 能，比过 |
| `-count_frames` | 数每一路有多少帧 | 读到底后看 [`FrameReader::frames_read`](API.md#framereaderframes_read) | 能，比过 |
| `-count_packets` | 数每一路有多少个包 | 自己数：用 [`PacketReader`](API.md#packetreader)，`while packets.next()? is Some(_)` | 能，比过 |
| `-show_error` | 哪里出了错 | [错误](API.md#ffmpegerror)的 `message()` | 能，比过 |
| `-show_program_version` | 是哪个版本 | `ffmpeg::version()` | 能，比过 |
| `-show_library_versions` | 各个库的版本 | 都出自同一份；`ffmpeg::version()` 就是它 | 能，比过 |
| `-show_versions` | 两样都要 | `ffmpeg::version()` | 能，比过 |
| `-show_pixel_formats` | 列出像素格式 | `ffmpeg::pixel_formats()` | 能，比过 |
| `-show_log` | 解码器说的话，连同说的是哪一帧 | [`set_log_level`](API.md#set_log_level) 能打印出来，但不说是哪一帧 | 还不能（先不做） |
| `-show_private_data` | 个别编码才有的字段（默认开） | 有哪些字段见 [`StreamInfo`](API.md#streaminfo) | 用不着 |
| `-private` | 同上 | 同 `-show_private_data` | 用不着 |
| `-find_stream_info` | 文件头没说的，去数据里找（默认开） | 本来就会 | 用不着 |
| `-show_entries` | 只打印这几个字段 | 不打印东西，直接取字段 | 用不着 |
| `-show_optional_fields` | 空的字段也打印 | 没有就是 `None` 或者空 | 用不着 |
| `-output_format` 7.1 起 | 打印成 JSON、CSV、XML…… | 程序拿到的是值，不是文字 | 用不着 |
| `-print_format` | 同上 | 同 `-output_format` | 用不着 |
| `-of` | 同上 | 同 `-output_format` | 用不着 |
| `-data_dump_format` 9.0 起 | `-show_data` 打印成什么样 | 程序拿到的就是字节 | 用不着 |
| `-sections` | 列出能打印哪些 | [API.md](API.md) | 用不着 |
| `-unit` | 打印单位 | 时间都以 `_us` 结尾（微秒），别的见 [API.md](API.md) | 用不着 |
| `-prefix` | 把 1500000 写成 1.5 M | 程序拿到的是数 | 用不着 |
| `-byte_binary_prefix` | 按 1024 进位 | 程序拿到的是数 | 用不着 |
| `-sexagesimal` | 时间写成 0:01:30 | 程序拿到的是数 | 用不着 |
| `-pretty` | 上面四样都要 | 程序拿到的是数 | 用不着 |
| `-bitexact` | 不打印版本号，方便比较 | 不打印东西 | 用不着 |
| `-o` | 写进文件 | 不打印东西 | 用不着 |
| `-print_filename` | 打印时换个文件名 | 不打印东西 | 用不着 |

## `ffplay`：播放

| 选项 | 干什么 | 我们怎么写 | 状态 |
| --- | --- | --- | --- |
| `-i` | 放哪个文件 | [`Player::open`](../ffmpeg_player/API.md#opening--closing) | 能 |
| `-ss` | 从这个时间开始 | `play` 之前先 [`Player::seek`](../ffmpeg_player/API.md#transport--tracks-all-non-blocking) | 能 |
| `-t` | 放这么久 | [`Player::state`](../ffmpeg_player/API.md#polling-all-non-blocking) 的 `position_us` 到了就 `pause` | 能 |
| `-volume` | 音量 | [`Player::set_volume`](../ffmpeg_player/API.md#transport--tracks-all-non-blocking) | 能 |
| `-an` | 不要声音 | `set_volume` 设成 0 | 能 |
| `-vn` | 不要画面 | 不去取就行 | 能 |
| `-sn` | 不要字幕 | `select_subtitles` 设成 `None` | 能 |
| `-ast` | 放哪条音轨 | [`Player::select_audio`](../ffmpeg_player/API.md#transport--tracks-all-non-blocking) | 能 |
| `-sst` | 用哪条字幕 | [`Player::select_subtitles`](../ffmpeg_player/API.md#transport--tracks-all-non-blocking) | 能 |
| `-vst` | 放哪一路画面 | 放最好的那一路；[`Reader`](API.md#readoptions) 可以用 `video_stream` 选 | 还不能（先不做） |
| `-loop` | 循环播放 | 放完了就 `seek` 到 0 再 `play` | 能 |
| `-stats` | 显示进度 | [`Player::state`](../ffmpeg_player/API.md#polling-all-non-blocking) | 能 |
| `-autorotate` | 手机竖拍的自动转正（默认开） | 播放器选项里的 `upright` | 能 |
| `-hwaccel` 7.1 起 | 用显卡解码 | 播放器选项里的 `hardware` | 能 |
| `-framedrop` | 来不及放的帧就跳过 | 本来就会；跳了几帧看 `dropped_frames` | 用不着 |
| `-sync` | 跟着声音走、画面走，还是时钟走 | 跟着声音；没有声音就跟时钟 | 用不着 |
| `-infbuf` | 往前读多少不设上限 | 播放器选项里的 `buffer_high_ms` | 用不着 |
| `-af` | 声音的滤镜 | 只能自己用 `Reader`、[`Filter`](API.md#filter) 和 `audio_out` 接 | 还不能（先不做） |
| `-vf` | 画面的滤镜 | 只能自己用 `Reader` 和 [`Filter`](API.md#filter) 接；拿到的每一帧程序也可以自己改 | 还不能（先不做） |
| `-filter_threads` | 滤镜用几个线程 | 同 `-vf` | 还不能（先不做） |
| `-f` | 指明是哪种格式 | 只有 [`Reader`](API.md#readoptions) 的 `input` 能指明 | 还不能（先不做） |
| `-genpts` | 文件里缺的时间自己补上 | 只有 `Reader` 行：[`input`](API.md#input-1) 里写 `fflags` | 还不能（先不做） |
| `-codec` | 用哪个解码器 | 用这种编码默认的那个 | 还不能（先不做） |
| `-vcodec` | 画面的 | 同 `-codec` | 还不能（先不做） |
| `-acodec` | 声音的 | 同 `-codec` | 还不能（先不做） |
| `-scodec` | 字幕的 | 同 `-codec` | 还不能（先不做） |
| `-bytes` | 按字节跳转，不按时间 | 一直按时间 | 还不能（先不做） |
| `-fast` | 解得快一点，但不那么准 | 一直按标准解 | 还不能（先不做） |
| `-lowres` | 只解一半、四分之一大小 | 播放器选项的 `width`、`height` 是解码之后再缩 | 还不能（先不做） |
| `-drp` | 时间由谁来排顺序 | 按格式自己判断 | 用不着 |
| `-find_stream_info` | 文件头没说的，去数据里找（默认开） | 本来就会 | 用不着 |
| `-showmode` | 把声音画成波形或频谱 | 滤镜 `showwaves`、`showspectrum` 能画出来 | 还不能（先不做） |
| `-rdftspeed` | 频谱多久画一次 | 同 `-showmode` | 还不能（先不做） |
| `-x` | 窗口多宽 | 窗口是程序自己的 | 用不着 |
| `-y` | 窗口多高 | 窗口是程序自己的 | 用不着 |
| `-left` | 窗口在哪 | 窗口是程序自己的 | 用不着 |
| `-top` | 窗口在哪 | 窗口是程序自己的 | 用不着 |
| `-fs` | 全屏 | 窗口是程序自己的 | 用不着 |
| `-noborder` | 不要边框 | 窗口是程序自己的 | 用不着 |
| `-alwaysontop` | 总在最前 | 窗口是程序自己的 | 用不着 |
| `-window_title` | 窗口标题 | 窗口是程序自己的 | 用不着 |
| `-nodisp` | 不要窗口 | 播放器本来就没有窗口 | 用不着 |
| `-video_bg` 9.0 起 | 透明的片子后面垫什么 | 画面带着透明度给程序 | 用不着 |
| `-enable_vulkan` 7.1 起 | 用 Vulkan 画 | 画面由程序自己画 | 用不着 |
| `-vulkan_params` 7.1 起 | 它的设置 | 画面由程序自己画 | 用不着 |
| `-seek_interval` | 方向键一次跳多远 | 按键是程序自己的 | 用不着 |
| `-exitonkeydown` | 按任意键就退出 | 按键是程序自己的 | 用不着 |
| `-exitonmousedown` | 点一下就退出 | 按键是程序自己的 | 用不着 |
| `-autoexit` | 放完就退出 | [`Player::state`](../ffmpeg_player/API.md#polling-all-non-blocking) 的 `status` 会说放完了 | 用不着 |
