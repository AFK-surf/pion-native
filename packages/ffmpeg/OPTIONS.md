# Every option of `ffmpeg`, `ffprobe` and `ffplay`, and what to write here

[中文](OPTIONS.zh.md) · [README](README.md) · [Every type and function](API.md)

You know the option and want the same from this package: look it up here. These are all the options that the three programs have of their own in FFmpeg 5.1, 7.1 and 9.0, as `ffmpeg -h long` lists them. Options of one encoder, container or filter (`-crf`, `-movflags`, `scale=...`) are not here, since they stay as they are: `("crf", "20")` goes into `options`, and the filter's text into `filter`. Whole commands, such as cutting, joining or drawing subtitles on the pictures, are in [Commands that you know](README.md#commands-that-you-know).

| State | What it means |
| --- | --- |
| yes, compared | The command and the Pion lines ran side by side and made the same: every packet, every time, and what the file says of its streams. Where something differs, the row says what |
| yes | It can be done as the row says, but was not compared with the command |
| passed on | It is an option of FFmpeg's libraries: write it into `options` |
| not needed | It is always so, or makes sense only where somebody types commands |
| not yet (worth it) | It cannot be done yet, but will be |
| not yet (not planned) | It cannot be done, and few would use it. Tell us if you need it |

The lines are pieces of [one program](e2e/options/src/main.pion), each with its command above it, and [a script](e2e/options/compare.sh) runs both, last with FFmpeg 7.1.6. `options` are in three places: those of an encoder in `VideoConfig` and `AudioConfig`, those of the container in `WriterConfig`.

## `ffmpeg`

### Input, output and time

| Option | What it does | With this package | State |
| --- | --- | --- | --- |
| `-f` | Names the format instead of finding it out | Of the output: `format: "matroska"` in [`WriterConfig`](API.md#writerconfig). Of the input: `input: Some(ffmpeg::raw_video("yuv420p", 640, 360, 25))` in [`Clip`](API.md#clip) | yes, compared |
| `-ss` | Begins at this time | `ffmpeg::transcode("in.mp4", "out.mp4", start_us=1500000L)` | yes, compared |
| `-t` | Takes so much, no more | `ffmpeg::transcode("in.mp4", "out.mp4", end_us=Some(2000000L))`; the end counts from the beginning of the film, so it is the start plus the length | yes, compared |
| `-to` | Ends at this time | `ffmpeg::transcode("in.mp4", "out.mp4", start_us=1000000L, end_us=Some(3000000L))` | yes, compared |
| `-sseof` | Begins so long before the end | `ffmpeg::transcode("in.mp4", "out.mp4", start_us=length - 1500000L)` with the length from [`probe`](API.md#probe) | yes, compared |
| `-accurate_seek` | Begins at the very picture (that is so), or with `-noaccurate_seek` at the keyframe before it | Always exact. For the keyframe before: `start_us` from [`keyframe_before`](API.md#keyframe_before) | yes, compared, differs: the command drops the first 8 of these pictures again |
| `-seek_timestamp` | `-ss` counts by the clock of the file, not from its beginning | `start_us` less what [`PacketReader::clock_us`](API.md#packetreaderclock_us) says, the file's clock at its beginning | yes, compared |
| `-stream_loop` | Plays the input again and again | `ffmpeg::remux("out.mp4", [c, c, c])` with the same clip; to encode, join them with the filter `concat` | yes, compared, differs: about 0.02 s less between two rounds |
| `-itsoffset` | Moves an input in time | `ffmpeg::Track::{ ..ffmpeg::track("music.mp3"), offset_us: 500000L }`; to encode, the filters `adelay` and `setpts` | yes, compared |
| `-itsscale` | Stretches the times of an input | To copy: `bsf=[("v", "setts=pts=2*PTS:dts=2*DTS:duration=2*DURATION")]` in [`remux`](API.md#remux); to encode: `filter="setpts=2*PTS"` | yes, compared, differs: the last picture lasts 33 ms longer |
| `-shortest` | Ends with the shortest input | To copy, `tracks` end with the clips by themselves. To encode: `end_us` of the others from [`probe`](API.md#probe) | yes, compared, differs: one more packet of sound |
| `-shortest_buf_duration` from 7.1 | How much `-shortest` keeps waiting in memory | Nothing waits, since the ends are known before | not needed |
| `-fs` | Ends once the file is so large | `if p.bytes_written > 200000L` and then `t.stop()?` in the loop around [`Transcoder::step`](API.md#transcoderstep) | yes, compared, differs: stops two pictures later |
| `-frames` | Ends after so many pictures (or packets) | `end_us=Some(1000000L)`: 30 pictures, where a second has 30. One picture alone: [`picture_at`](API.md#picture_at) | yes, compared, differs: the sound is 2 ms longer |
| `-vframes` | The same as `-frames:v` | As `-frames` | yes, compared, differs: the sound is 2 ms longer |
| `-aframes` | The same as `-frames:a`: packets of sound | `audio_filter="atrim=end_sample=51200"`: samples, for AAC 1024 in a packet | yes, compared |
| `-re` | Reads no faster than the film plays | Call [`step`](API.md#remuxerstep) only when its `copied_us` is due | yes |
| `-readrate` | The same at another speed | As `-re`, with the time that went by times the speed | yes |
| `-readrate_initial_burst` from 7.1 | So many seconds at once at the beginning | As `-re`, with these seconds added | yes |
| `-readrate_catchup` from 9.0 | How fast it catches up when it fell behind | As `-re`; nothing holds it back once it is late | yes |
| `-copyts` | Keeps the times of the input, instead of beginning at 0 | `options: [("output_ts_offset", "1")]` in [`WriterConfig`](API.md#writerconfig), in seconds: where it starts in the input | yes, compared |
| `-start_at_zero` | With `-copyts`: begin at 0 all the same | It always does | not needed |
| `-isync` | Lines one input up with the clock of another | Two files with a clock of their own (MPEG-TS): `offset_us` in [`Track`](API.md#track) from the two `clock_us` | not yet (not planned) |

### Which streams

| Option | What it does | With this package | State |
| --- | --- | --- | --- |
| `-map` | Chooses the streams of an output | `map=["0:v", "1:a"]` in `transcode` and [`output`](API.md#output); to copy, `streams` of [`remux`](API.md#remux) | yes, compared |
| `-vn` | No pictures | `ffmpeg::transcode("in.mp4", "out.m4a", map=["0:a"])` | yes, compared |
| `-an` | No sound | `ffmpeg::transcode("in.mp4", "out.mp4", map=["0:v"])` | yes, compared |
| `-sn` | No subtitles | Name what you do want: `map=["0:v", "0:a:0"]` | yes, compared |
| `-dn` | No other data | They never go along unless `copy_unknown=true` or named in [`Streams::Only`](API.md#streams) | not needed |
| `-ignore_unknown` | Passes over streams of an unknown kind | They are passed over unless `copy_unknown=true` | not needed |
| `-copy_unknown` | Copies streams of an unknown kind | `ffmpeg::remux("out.mov", [ffmpeg::clip("data.mov")], copy_unknown=true)` (or `streams=ffmpeg::Streams::Only([0, 1])` for a named stream) | yes, compared |
| `-dcodec` | `-c` for streams of other data | Copy as `-copy_unknown` (`copy_unknown=true` or `streams=ffmpeg::Streams::Only([0, 1])` in [`remux`](API.md#remux)); [`PacketReader`](API.md#packetreader) reads their bytes | yes, compared |
| `-dframes` | `-frames` for streams of other data | `ffmpeg::Clip::{ ..ffmpeg::clip("data.mov"), end_us: Some(1000000L) }` with `copy_unknown=true` in [`remux`](API.md#remux) (by time, not a packet count) | yes |
| `-discard` | Has the demuxer or decoder leave out frames, such as all but keyframes | Only for a [`Reader`](API.md#readerset_video_discard), and only pictures that no other needs | not yet (not planned) |
| `-program` | Makes a program (channel) of a transport stream | All streams go into one | not yet (not planned) |
| `-stream_group` from 7.1 | Makes a group of streams (tiles of a picture, layers of sound) | For HEIF tiles and IAMF alone | not yet (not planned) |
| `-streamid` | Sets the number a stream has in the container (the PID of MPEG-TS) | `options: [("mpegts_start_pid", "300")]` in [`WriterConfig`](API.md#writerconfig): the first stream is 300, the next 301 and so on | yes, compared |
| `-recast_media` | Lets a decoder of another kind take a stream | Hardly ever needed | not yet (not planned) |

### Codecs and quality

| Option | What it does | With this package | State |
| --- | --- | --- | --- |
| `-c` | Names the encoder, or `copy`; before `-i` the decoder | `encoder: "libx264"` in [`VideoConfig`](API.md#videoconfig) or [`AudioConfig`](API.md#audioconfig), `"copy"` too; to copy all, `ffmpeg::remux("out.mkv", [ffmpeg::clip("in.mp4")])`; before `-i`: `input(decoders=[("v", "h264"), ("a", "aac")])` in [`Input`](API.md#input) | yes, compared |
| `-codec` | The same as `-c` | As `-c` | yes, compared |
| `-vcodec` | The same as `-c:v` | `encoder: "libx265"` in [`VideoConfig`](API.md#videoconfig) | yes, compared |
| `-acodec` | The same as `-c:a` | `encoder: "libmp3lame"` in [`AudioConfig`](API.md#audioconfig) | yes, compared |
| `-scodec` | The same as `-c:s` | `encoder: "webvtt"` in [`SubtitlesConfig`](API.md#subtitlesconfig), with the cues of [`read_subtitles`](API.md#read_subtitles) | yes, compared |
| `-b` | Bits per second | `bit_rate: 500000L` in [`VideoConfig`](API.md#videoconfig) | yes, compared |
| `-ab` | The same as `-b:a` | `bit_rate: 96000L` in [`AudioConfig`](API.md#audioconfig) | yes, compared |
| `-q` | A fixed quality instead of a rate | `options: [("flags", "+qscale"), ("global_quality", "354")]` in [`VideoConfig`](API.md#videoconfig): 118 for each step, so this is `-q:v 3`. x264 and x265 have `crf` for it | passed on |
| `-qscale` | The same as `-q` | As `-q` | passed on |
| `-aq` | The same as `-q:a` | As `-q`, in the `options` of [`AudioConfig`](API.md#audioconfig) | passed on |
| `-profile` | The profile of the codec | `options: [("profile", "baseline")]` in [`VideoConfig`](API.md#videoconfig) | passed on |
| `-pass` | Encodes in two passes | `ffmpeg::measure("in.mp4", "two.log", video)`, then the same `video` with `measured: "two.log"` | yes, compared |
| `-passlogfile` | Where the first pass keeps its numbers | The second argument of [`measure`](API.md#measure) | yes, compared |
| `-force_key_frames` | Keyframes at the times given | `keyframes` in [`VideoConfig`](API.md#videoconfig) with [`Keyframes`](API.md#keyframes-2): `Keyframes::Every`, `Keyframes::At([1000000L, 2500000L])` or `Keyframes::Source` | yes, compared |
| `-rc_override` | Another quality for some stretches | Encode the stretches apart and join them with [`remux`](API.md#remux) | not yet (not planned) |
| `-intra_matrix` | Another table of quantizers for MPEG-2 and MPEG-4 | Hardly ever needed | not yet (not planned) |
| `-inter_matrix` | The same for pictures made from others | Hardly ever needed | not yet (not planned) |
| `-chroma_intra_matrix` | The same for colour | Hardly ever needed | not yet (not planned) |
| `-bits_per_raw_sample` | How many bits of a sample count | `options: [("bits_per_raw_sample", "24")]` in [`VideoConfig`](API.md#videoconfig) | passed on |
| `-pre` | Reads options of the encoder from a preset file | Write what stands in the file as `options`; the presets of x264 and x265 are `("preset", "slow")` | passed on |
| `-vpre` | The same for pictures | As `-pre` | passed on |
| `-apre` | The same for sound | As `-pre` | passed on |
| `-spre` | The same for subtitles | As `-pre` | passed on |
| `-fpre` | The same, with the path of the file | As `-pre` | passed on |
| `-target` | All settings for a DVD, VCD or DV at once | Spelled out: [`-target` in the examples](e2e/options/src/main.pion) has those of `pal-dvd` | yes, compared |
| `-bitexact` | Leaves out what differs from version to version | `("fflags", "+bitexact")` for the container, `("flags", "+bitexact")` for each encoder | passed on |

### Pictures

| Option | What it does | With this package | State |
| --- | --- | --- | --- |
| `-r` | Pictures a second; before `-i` how the input is counted | `video=Some(ffmpeg::video_config(fps=10))`; for the input `filter="settb=1/60,setpts=N"` | yes, compared |
| `-fpsmax` | At most so many a second | Ask [`probe`](API.md#probe) first: `let fps = if film.fps_num > 24 * film.fps_den { 24 } else { 0 }` | yes, compared |
| `-fps_mode` | Even or uneven times | Even by itself. As in the input: `variable_rate: true` in [`VideoConfig`](API.md#videoconfig) | yes, compared, differs: the command rounds the times to its frame rate, this does not |
| `-vsync` until 7.1 | The old name of `-fps_mode` | As `-fps_mode` | yes, compared, differs: the command rounds the times to its frame rate, this does not |
| `-frame_drop_threshold` | How late a picture may be before it is dropped | Only the usual one | not yet (not planned) |
| `-force_fps` | Takes the frame rate though the encoder does not list it | The nearest one that the encoder takes is taken | not yet (not planned) |
| `-s` 5.1 only | The size | `video=Some(ffmpeg::video_config(width=320, height=180))`; with only one of them the shape stays | yes, compared |
| `-aspect` | The shape in which it is shown | `filter="setdar=4/3"` | yes, compared |
| `-pix_fmt` | The pixel format | `pixel_format: "yuv422p"` in [`VideoConfig`](API.md#videoconfig) | yes, compared |
| `-vf` | Filters for the pictures | `ffmpeg::transcode("in.mp4", "out.mp4", filter="hflip")` | yes, compared |
| `-top` until 7.1 | Which field comes first | `filter="setfield=tff"` | yes, compared |
| `-autorotate` | Turns films of phones upright (that is so) | Always, when it encodes. Not turned: [`Reader`](API.md#readeropen) without `upright` | yes, compared |
| `-autoscale` | All pictures in the size of the first (that is so) | Always; it cannot be turned off | not yet (not planned) |
| `-apply_cropping` from 7.1 | Cuts off the edges that the file says are not shown (that is so) | Always; it cannot be turned off | not yet (not planned) |
| `-display_rotation` from 7.1 | Says how players should turn the film, without encoding | `rotation` on [`remux`](API.md#remux) / [`Remuxer`](API.md#remuxercreate) or copy [`VideoConfig`](API.md#videoconfig) (clockwise, only 0, 90, 180 and 270; `-display_rotation 90` → `Some(270)`). Unset keeps the input's value (MP4, MOV, M4V, 3GP, Matroska, WebM) | yes, compared |
| `-display_hflip` from 7.1 | The same, mirrored left and right | `mirrored=Some(true), rotation=Some(0)` on [`remux`](API.md#remux) / [`Remuxer`](API.md#remuxercreate) or copy [`VideoConfig`](API.md#videoconfig). Unset keeps the input's value | yes, compared |
| `-display_vflip` from 7.1 | The same, upside down | `mirrored=Some(true), rotation=Some(180)` on [`remux`](API.md#remux) / [`Remuxer`](API.md#remuxercreate) or copy [`VideoConfig`](API.md#videoconfig). Unset keeps the input's value | yes, compared |
| `-mastering_display` from 9.0 | On which screen an HDR film was made | Goes along by itself. Another: `light` in the [`VideoConfig`](API.md#videoconfig) of a `Writer` | yes, compared |
| `-content_light` from 9.0 | How bright an HDR film gets | As `-mastering_display` | yes, compared |

### Sound

| Option | What it does | With this package | State |
| --- | --- | --- | --- |
| `-ar` | Samples a second | `audio=Some(ffmpeg::audio_config(sample_rate=22050, channels=1))` | yes, compared |
| `-ac` | Channels | The same, `channels` | yes, compared |
| `-af` | Filters for the sound | `ffmpeg::transcode("in.mp4", "out.mp4", audio_filter="atempo=1.25")` | yes, compared |
| `-vol` 5.1 only | Louder or quieter; 256 is as it was | `audio_filter="volume=0.5"` | yes, compared |
| `-sample_fmt` | The format of the samples | `audio_filter="aformat=sample_fmts=s32"` | yes, compared |
| `-channel_layout` | Which channels, by name | `audio_filter="aformat=channel_layouts=stereo"` | yes, compared |
| `-ch_layout` | The same | As `-channel_layout` | yes, compared |
| `-map_channel` 5.1 only | Takes single channels | `audio_filter="pan=mono\|c0=c1"` | yes, compared |
| `-async` 5.1 only | Fills gaps in the sound, so that it stays in step | `audio_filter="aresample=async=1"` | yes, compared |
| `-adrift_threshold` until 7.1 | Did something for `-async`, nothing any more | FFmpeg 9.0 has it no longer | not needed |
| `-apad` | Silence behind the sound until the pictures end | `audio_filter="apad=whole_dur=4"` with the length from [`probe`](API.md#probe) | yes, compared |
| `-guess_layout_max` | Up to how many channels a layout is guessed | `layout` of [`raw_audio`](API.md#raw_audio) says it for data without a header | not yet (not planned) |

### Tags, chapters and marks

| Option | What it does | With this package | State |
| --- | --- | --- | --- |
| `-metadata` | Sets a tag of the file, or of one stream | `tags: [("title", "Walk")]` in [`Metadata`](API.md#metadata), `tags: [("language", "fra")]` in [`AudioConfig`](API.md#audioconfig) | yes, compared |
| `-map_metadata` | Takes the tags of another file, or none | None: `keep_metadata: false` in [`Output`](API.md#output). Another file's: `ffmpeg::Metadata::{ tags: b.tags, chapters: b.chapters, cover: None }` | yes, compared, differs: the languages of the streams stay |
| `-map_chapters` | The same for chapters | `chapters` of the same [`Metadata`](API.md#metadata) | yes, compared |
| `-timestamp` | Says when it was recorded | `tags: [("creation_time", "2026-01-02T03:04:05Z")]` | yes, compared |
| `-timecode` | Sets the timecode of the first picture | `tags: [("timecode", "01:00:00:00")]` | yes, compared |
| `-disposition` | Marks a stream: default, forced, comment | `dispositions=[("a:0", "default"), ("a:1", "comment")]` | yes, compared |
| `-attach` | Puts a file in, a font as a rule | `attachments=[font]`, made by [`attachment`](API.md#attachment-1) | yes, compared |
| `-dump_attachment` | Takes such a file out | `ffmpeg::read_attachment(source, a.index)?` | yes, compared |

### Filters

| Option | What it does | With this package | State |
| --- | --- | --- | --- |
| `-filter` | Filters for one stream | As `-vf` and `-af` | yes, compared |
| `-filter_complex` | Filters with several inputs or outputs | `graph="[0:v][1:v]hstack[v]"` in [`Transcoder::open`](API.md#transcoderopen) | yes, compared |
| `-lavfi` | The same | As `-filter_complex` | yes, compared |
| `-filter_complex_script` until 7.1 | The same, from a file | `graph` is a text, which the program may read from a file | yes |
| `-filter_script` until 7.1 | `-filter` from a file | `filter` is a text, which the program may read from a file | yes, compared |
| `-filter_threads` | How many threads the filters may use | `threads` of [`WriterConfig`](API.md#writerconfig), for the encoder too | yes |
| `-filter_complex_threads` | The same for `-filter_complex` | `threads` of [`Transcoder::open`](API.md#transcoderopen), for the decoders too | yes |
| `-reinit_filter` | Begins the filters anew when a picture has another size (that is so) | Always, and the output keeps its size; it cannot be turned off | not yet (not planned) |
| `-drop_changed` from 9.0 | Leaves such pictures out instead | They are scaled to the first size | not yet (not planned) |
| `-auto_conversion_filters` | Converts formats between the filters (that is so) | It always does | not needed |
| `-filter_buffered_frames` from 9.0 | How many pictures may wait in a graph | There is a limit already | not needed |

### Graphics cards

| Option | What it does | With this package | State |
| --- | --- | --- | --- |
| `-hwaccel` | Decodes on the graphics card | `hardware: ffmpeg::Hardware::Auto` in [`ReadOptions`](API.md#readoptions), [`Clip`](API.md#clip), or [`transcode`](API.md#transcode) | yes |
| `-hwaccels` | Lists the kinds that this FFmpeg knows | `ffmpeg::hwaccels()`; of the FFmpeg that comes along `cuda` only where there is a card of NVIDIA | yes, compared |
| `-hwaccel_device` | Which card decodes | The system's first one | not yet (not planned) |
| `-hwaccel_output_format` | Leaves the pictures in the card's memory | For display: `surfaces` in [`ReadOptions`](API.md#readoptions) and [`Reader::read_decoded`](API.md#readerread_decoded) (macOS, iOS). For transcoding: `hardware: ffmpeg::Hardware::Auto` on [`Clip`](API.md#clip) or [`transcode`](API.md#transcode) keeps pictures in GPU memory automatically when decoder and encoder share a device and no user filter or colour conversion intervenes; [`Transcoder::hardware`](API.md#transcoderhardware) reports `decode`, `scale`, `encode` and `zero_copy` | yes |
| `-init_hw_device` | Opens a card for decoders, filters and encoders to share | Shared automatically on the default card within a [`Transcoder`](API.md#transcoder) when `hardware: ffmpeg::Hardware::Auto` is set (uses the default card; cannot select which card) | yes |
| `-filter_hw_device` | Which of them the filters use | As `-init_hw_device`: scaling stays on the card (`scale_cuda`, `scale_vaapi`) when colours match; user filters download to memory | yes |
| `-vaapi_device` | Which card VAAPI uses | The system's first one | not yet (not planned) |
| `-qsv_device` | Which card Quick Sync uses | The system's first one | not yet (not planned) |

### Containers and packets

| Option | What it does | With this package | State |
| --- | --- | --- | --- |
| `-bsf` | Changes packets without encoding | `bsf=[("v", "h264_metadata=level=4.2")]` in [`remux`](API.md#remux); not for streams that are encoded | yes, compared |
| `-vbsf` 5.1 only | The old name of `-bsf:v` | As `-bsf` | yes |
| `-absf` 5.1 only | The old name of `-bsf:a` | As `-bsf` | yes |
| `-tag` | Sets the four letters that name the codec | `codec_tags=[("v", "DIVX")]` in [`remux`](API.md#remux), or `codec_tags` in [`WriterConfig`](API.md#writerconfig) | yes, compared |
| `-vtag` | The same for pictures | As `-tag` | yes |
| `-atag` | The same for sound | As `-tag` | yes |
| `-stag` | The same for subtitles | As `-tag` | yes |
| `-muxdelay` | How long before its time a packet may come, in MPEG streams | `options: [("max_delay", "200000")]` in [`WriterConfig`](API.md#writerconfig), in microseconds | passed on |
| `-muxpreload` | How long before the first picture an MPEG program stream begins | `options: [("preload", "100000")]` in [`WriterConfig`](API.md#writerconfig), in microseconds | passed on |
| `-time_base` | In which unit the container counts time | For MP4 and MOV `options: [("video_track_timescale", "90000")]` in [`WriterConfig`](API.md#writerconfig); the others choose for themselves | yes, compared |
| `-enc_time_base` | In which unit the encoder counts time | Follows from the frame rate | not yet (not planned) |
| `-copytb` | Which unit a copy takes over | The one that suits the container | not yet (not planned) |
| `-copyinkf` | Copies pictures before the first keyframe too | Never: no player could show them | not yet (not planned) |
| `-copypriorss` | Copies what lies before the start | From the keyframe before the start on, never earlier | not yet (not planned) |
| `-dts_delta_threshold` | From which jump in the times on it is taken for a new clock | Decided by the format | not yet (not planned) |
| `-dts_error_threshold` | From which jump on it is taken for a mistake | As `-dts_delta_threshold` | not yet (not planned) |
| `-sdp_file` | Writes the description that receivers of RTP need | RTP is sent as MPEG-TS, which needs none | not yet (not planned) |
| `-find_stream_info` | Looks into the packets for what the header does not say (that is so) | It always does; `probesize` and `analyzeduration` in [`input`](API.md#input-1) say how far | not needed |
| `-thread_queue_size` | How many packets may wait between two threads | Set by itself | not needed |
| `-max_muxing_queue_size` | How many packets may wait until all streams have begun | Set by itself | not needed |
| `-muxing_queue_data_threshold` | From how many bytes on that limit counts | Set by itself | not needed |

### Subtitles

| Option | What it does | With this package | State |
| --- | --- | --- | --- |
| `-fix_sub_duration` | Ends each subtitle where the next begins | For text: set `end_us` of each [`Cue`](API.md#cue) between `read_subtitles` and `write_subtitles` | not yet (not planned) |
| `-fix_sub_duration_heartbeat` from 7.1 | The same at each keyframe of a live stream | As `-fix_sub_duration` | not yet (not planned) |
| `-canvas_size` | How large the picture is that subtitles made of pictures belong to | Read from the stream; `NO_CANVAS` where it does not say | not yet (not planned) |

### While it runs

| Option | What it does | With this package | State |
| --- | --- | --- | --- |
| `-stats` | Says how far it is | `copied_us` and `total_us` of each [`Transcoder::step`](API.md#transcoderstep) | yes |
| `-stats_period` | How often it says so | `budget_ms` of [`Transcoder::step`](API.md#transcoderstep) | yes |
| `-progress` | The same for programs | As `-stats` | yes |
| `-xerror` | Ends at the first error | `transcode` ends at the first damaged piece | yes, compared |
| `-max_error_rate` | How much may be damaged before it counts as failed | [`Transcoder::step`](API.md#transcoderstep) tells of each damaged piece, so the program can count | yes |
| `-abort_on` | Fails when the output is empty | Always: `COPY_EMPTY` | yes, compared |
| `-y` | Replaces a file that is there | Always, once the new one is complete | not needed |
| `-n` | Never replaces one | The program looks first | not needed |
| `-stdin` | Listens to the keyboard (that is so) | It never does | not needed |
| `-timelimit` | Ends after so much time of the processor | `close` or `stop` at any time | not needed |
| `-benchmark` | Prints the time and memory it took | The program measures itself | not needed |
| `-benchmark_all` | The same for each part | The program measures itself | not needed |
| `-debug_ts` | Prints the times of each packet on its way | For work on FFmpeg itself | not needed |
| `-dump` | Prints each packet of the input | `while packets.next()? is Some(p)` with a [`PacketReader`](API.md#packetreader) | yes |
| `-hex` | With their bytes | `ffmpeg::PacketReader::open(film, stream=Some(0), data=true)?` | yes |
| `-psnr` 5.1 only | How far the new pictures are from the old | The filter `psnr` on both films, read by [`Filter::note`](API.md#filternote) | yes |
| `-vstats` | Writes size and quality of each picture encoded into a file | The sizes: `size` of each [`PacketInfo`](API.md#packetinfo) of the new film | not yet (not planned) |
| `-vstats_file` | Into which file | As `-vstats` | not yet (not planned) |
| `-vstats_version` | In which form | As `-vstats` | not yet (not planned) |
| `-stats_enc_pre` from 7.1 | Writes what goes into the encoder into a file | The times: a [`FrameReader`](API.md#framereader) on the film | not yet (not planned) |
| `-stats_enc_post` from 7.1 | What comes out of it | As `-vstats` | not yet (not planned) |
| `-stats_mux_pre` from 7.1 | What goes into the container | As `-vstats` | not yet (not planned) |
| `-stats_enc_pre_fmt` from 7.1 | In which form | As `-stats_enc_pre` | not yet (not planned) |
| `-stats_enc_post_fmt` from 7.1 | In which form | As `-vstats` | not yet (not planned) |
| `-stats_mux_pre_fmt` from 7.1 | In which form | As `-vstats` | not yet (not planned) |
| `-qphist` until 7.1 | Did something once, nothing any more | FFmpeg 9.0 has it no longer | not needed |
| `-print_graphs` from 9.0 | Prints how decoders, filters and encoders hang together | The program has said so itself | not needed |
| `-print_graphs_file` from 9.0 | Into a file | As `-print_graphs` | not needed |
| `-print_graphs_format` from 9.0 | In which form | As `-print_graphs` | not needed |

## In all three: `ffmpeg`, `ffprobe`, `ffplay`

### What this FFmpeg can do

| Option | What it does | With this package | State |
| --- | --- | --- | --- |
| `-version` | Which version it is | `ffmpeg::version()` | yes, compared |
| `-L` | Its licence | `ffmpeg::license()` | yes |
| `-license` from 9.0 | The same | As `-L` | yes |
| `-encoders` | Lists the encoders | One by its name: `ffmpeg::has_encoder("aac")` | yes, compared |
| `-decoders` | Lists the decoders | One by its name: `ffmpeg::has_decoder("aac")` | yes, compared |
| `-codecs` | Lists both | As `-encoders` and `-decoders` | yes, compared |
| `-bsfs` | Lists the bitstream filters | One by its name: `ffmpeg::has_bsf("h264_metadata")` | yes, compared |
| `-protocols` | Lists the protocols | One by its name: `ffmpeg::has_protocol("https")` | yes, compared |
| `-formats` | Lists the containers | `ffmpeg::demuxers()` and `ffmpeg::muxers()` | yes, compared |
| `-muxers` | Those it can write | `ffmpeg::muxers()` | yes, compared |
| `-demuxers` | Those it can read | `ffmpeg::demuxers()` | yes, compared |
| `-filters` | Lists the filters | `ffmpeg::filters()` | yes, compared |
| `-pix_fmts` | Lists the pixel formats | `ffmpeg::pixel_formats()` | yes, compared |
| `-sample_fmts` | Lists the formats of samples | `ffmpeg::sample_formats()` | yes, compared |
| `-layouts` | Lists the layouts of channels | `ffmpeg::channel_layouts()` | yes, compared |
| `-dispositions` | Lists the marks of `-disposition` | In the text of [`Remuxer::create`](API.md#remuxercreate) | not yet (not planned) |
| `-colors` | Lists the names of colours for filters | A colour may be written as a number: `color=0x336699` | not yet (not planned) |
| `-devices` | Lists the kinds of cameras, microphones and screens it can read | Cameras, microphones and screens: [`ffmpeg_devices`](../ffmpeg_devices/README.md) | yes |
| `-sources` | Lists the devices to record from | [`list`](../ffmpeg_devices/API.md#list) of `ffmpeg_devices` | yes |
| `-sinks` | Lists the devices to play on | [`audio_out`](../audio_out/README.md) plays on the one that the system is set to | not yet (not planned) |

### Help and messages

| Option | What it does | With this package | State |
| --- | --- | --- | --- |
| `-loglevel` | How much FFmpeg says | [`set_log_level`](API.md#set_log_level); nothing by itself | yes |
| `-v` | The same | As `-loglevel` | yes |
| `-report` | Writes all that is said into a file | An error says its reason in `message()` | not needed |
| `-hide_banner` | Does not print the version at the start | Nothing is printed | not needed |
| `-h` | Prints help | [API.md](API.md) | not needed |
| `-?` | The same | As `-h` | not needed |
| `-help` | The same | As `-h` | not needed |
| `--help` | The same | As `-h` | not needed |
| `-buildconf` | With which settings FFmpeg was built | For ours: [bundled/README.md](bundled/README.md#what-is-in-it) | not needed |
| `-max_alloc` | The largest piece of memory it may ask for | Pictures, text and attachments have limits of their own | not needed |
| `-cpuflags` | Which instructions of the processor it uses | For tests of FFmpeg itself | not needed |
| `-cpucount` | How many processors it believes in | `threads` says how many it uses | not needed |

## `ffprobe`: looking into a file

| Option | What it does | With this package | State |
| --- | --- | --- | --- |
| `-i` | Which file | [`probe`](API.md#probe); an address: [`Reader::open_url`](API.md#readeropen_url), then [`Reader::info`](API.md#readerinfo) | yes |
| `-f` | Names the format instead of finding it out | `input: Some(ffmpeg::raw_video("yuv420p", 640, 360, 25))` in [`ReadOptions`](API.md#readoptions), or [`input`](API.md#input-1) with the name of any other format; then [`Reader::open`](API.md#readeropen) and [`Reader::info`](API.md#readerinfo) | yes, compared |
| `-c` from 9.0 | Which decoder looks at the frames | FFmpeg's usual one for the codec | not yet (not planned) |
| `-codec` from 9.0 | The same | As `-c` | not yet (not planned) |
| `-select_streams` | Only these streams | `stream` of [`PacketReader::open`](API.md#packetreaderopen) and [`FrameReader::open`](API.md#framereaderopen) | yes, compared |
| `-read_intervals` | Only from here to there | `start_us` and `end_us` of the same two | yes, compared, differs: two more B pictures at the end |
| `-show_format` | Format, length, size, tags | [`MediaInfo`](API.md#mediainfo) of `probe` | yes, compared |
| `-show_streams` | All about each stream | `streams` in it: [`StreamInfo`](API.md#streaminfo) | yes, compared |
| `-show_chapters` | The chapters | `chapters` in it | yes, compared |
| `-show_programs` | The programs (channels) of a transport stream | `programs` in it: [`ProgramInfo`](API.md#programinfo) | yes, compared |
| `-show_stream_groups` from 7.1 | Groups of streams (tiles of a picture, layers of sound) | For HEIF tiles and IAMF alone | not yet (not planned) |
| `-show_packets` | Each packet: times, size, keyframe | `while packets.next()? is Some(p)` with a [`PacketReader`](API.md#packetreader) | yes, compared |
| `-show_frames` | Each picture and piece of sound, decoded | [`FrameReader`](API.md#framereader), which gives a [`FrameInfo`](API.md#frameinfo) each | yes, compared |
| `-analyze_frames` from 9.0 | Decodes a little, to say more of the streams (captions, grain) | `side_data` of the first frames of a [`FrameReader`](API.md#framereader) | yes |
| `-show_data` | The bytes of each packet | `ffmpeg::PacketReader::open(film, stream=Some(0), data=true)?`; those of the codec's header: [`PacketReader::codec_data`](API.md#packetreadercodec_data) | yes, compared |
| `-show_data_hash` | A checksum of them | The program makes it from the same bytes | yes, compared |
| `-count_frames` | Counts the pictures of each stream | [`FrameReader::frames_read`](API.md#framereaderframes_read) at the end | yes, compared |
| `-count_packets` | Counts the packets of each stream | Count them: `while packets.next()? is Some(_)` with a [`PacketReader`](API.md#packetreader) | yes, compared |
| `-show_error` | What went wrong | `message()` of the [error](API.md#ffmpegerror) | yes, compared |
| `-show_program_version` | Which version it is | `ffmpeg::version()` | yes, compared |
| `-show_library_versions` | The versions of its libraries | All of one build; `ffmpeg::version()` names it | yes, compared |
| `-show_versions` | Both | `ffmpeg::version()` | yes, compared |
| `-show_pixel_formats` | Lists the pixel formats | `ffmpeg::pixel_formats()` | yes, compared |
| `-show_log` | What decoders say, with the frame they say it of | [`set_log_level`](API.md#set_log_level) prints it, without the frame | not yet (not planned) |
| `-show_private_data` | Fields of single codecs (that is so) | The fields are listed in [`StreamInfo`](API.md#streaminfo) | not needed |
| `-private` | The same | As `-show_private_data` | not needed |
| `-find_stream_info` | Looks into the packets for what the header does not say (that is so) | It always does | not needed |
| `-show_entries` | Prints these fields alone | Nothing is printed: take the field | not needed |
| `-show_optional_fields` | Prints fields that are empty | Those are `None` or empty | not needed |
| `-output_format` from 7.1 | Prints JSON, CSV, XML ... | The program gets values, no text | not needed |
| `-print_format` | The same | As `-output_format` | not needed |
| `-of` | The same | As `-output_format` | not needed |
| `-data_dump_format` from 9.0 | In which form `-show_data` prints | The program gets the bytes | not needed |
| `-sections` | Lists what it can print | [API.md](API.md) | not needed |
| `-unit` | Prints units | Times end in `_us` (microseconds), the rest is said in [API.md](API.md) | not needed |
| `-prefix` | Prints 1.5 M for 1500000 | The program gets numbers | not needed |
| `-byte_binary_prefix` | With 1024 instead of 1000 | The program gets numbers | not needed |
| `-sexagesimal` | Prints times as 0:01:30 | The program gets numbers | not needed |
| `-pretty` | All four | The program gets numbers | not needed |
| `-bitexact` | Prints no versions, for comparing | Nothing is printed | not needed |
| `-o` | Into a file | Nothing is printed | not needed |
| `-print_filename` | Prints another name for the file | Nothing is printed | not needed |

## `ffplay`: playing

| Option | What it does | With this package | State |
| --- | --- | --- | --- |
| `-i` | Which film | [`Player::open`](../ffmpeg_player/API.md#opening--closing) | yes |
| `-ss` | Begins at this time | [`Player::seek`](../ffmpeg_player/API.md#transport--tracks-all-non-blocking) before `play` | yes |
| `-t` | Plays so long | `pause` once `position_us` of [`Player::state`](../ffmpeg_player/API.md#polling-all-non-blocking) is there | yes |
| `-volume` | How loud | [`Player::set_volume`](../ffmpeg_player/API.md#transport--tracks-all-non-blocking) | yes |
| `-an` | No sound | `set_volume` with 0 | yes |
| `-vn` | No pictures | Do not ask for any | yes |
| `-sn` | No subtitles | `select_subtitles` with `None` | yes |
| `-ast` | Which sound | [`Player::select_audio`](../ffmpeg_player/API.md#transport--tracks-all-non-blocking) | yes |
| `-sst` | Which subtitles | [`Player::select_subtitles`](../ffmpeg_player/API.md#transport--tracks-all-non-blocking) | yes |
| `-vst` | Which pictures | The best one; [`Reader`](API.md#readoptions) can choose by `video_stream` | not yet (not planned) |
| `-loop` | Again and again | At the end `seek` to 0 and `play` | yes |
| `-stats` | Says how far it is | [`Player::state`](../ffmpeg_player/API.md#polling-all-non-blocking) | yes |
| `-autorotate` | Turns films of phones upright (that is so) | `upright` in the options of the player | yes |
| `-hwaccel` from 7.1 | Decodes on the graphics card | `hardware` in the options of the player | yes |
| `-framedrop` | Leaves out pictures that come too late | It always does; `dropped_frames` counts them | not needed |
| `-sync` | Whether sound, pictures or a clock lead | The sound, or a clock where there is none | not needed |
| `-infbuf` | Reads ahead without a limit | `buffer_high_ms` in the options of the player | not needed |
| `-af` | Filters for the sound | Only with a `Reader`, a [`Filter`](API.md#filter) and `audio_out` | not yet (not planned) |
| `-vf` | Filters for the pictures | Only with a `Reader` and a [`Filter`](API.md#filter); the program may change each picture that it gets | not yet (not planned) |
| `-filter_threads` | How many threads the filters may use | As `-vf` | not yet (not planned) |
| `-f` | Names the format instead of finding it out | Only for a [`Reader`](API.md#readoptions), by `input` | not yet (not planned) |
| `-genpts` | Makes up times that the file lacks | Only for a `Reader`: `fflags` in [`input`](API.md#input-1) | not yet (not planned) |
| `-codec` | Which decoder | FFmpeg's usual one for the codec | not yet (not planned) |
| `-vcodec` | The same for pictures | As `-codec` | not yet (not planned) |
| `-acodec` | The same for sound | As `-codec` | not yet (not planned) |
| `-scodec` | The same for subtitles | As `-codec` | not yet (not planned) |
| `-bytes` | Seeks by bytes, not by time | Always by time | not yet (not planned) |
| `-fast` | Decodes faster and less exactly | Always exact | not yet (not planned) |
| `-lowres` | Decodes at a half or a quarter of the size | `width` and `height` in the options of the player scale after decoding | not yet (not planned) |
| `-drp` | Who puts the times in order, FFmpeg or the decoder | Decided by the format | not needed |
| `-find_stream_info` | Looks into the packets for what the header does not say (that is so) | It always does | not needed |
| `-showmode` | Shows the sound as waves or a spectrum | The filters `showwaves` and `showspectrum` make pictures of it | not yet (not planned) |
| `-rdftspeed` | How often that spectrum is drawn | As `-showmode` | not yet (not planned) |
| `-x` | The width of the window | The window is the program's own | not needed |
| `-y` | Its height | The window is the program's own | not needed |
| `-left` | Where it is | The window is the program's own | not needed |
| `-top` | Where it is | The window is the program's own | not needed |
| `-fs` | Over the whole screen | The window is the program's own | not needed |
| `-noborder` | Without a frame | The window is the program's own | not needed |
| `-alwaysontop` | Above all others | The window is the program's own | not needed |
| `-window_title` | Its title | The window is the program's own | not needed |
| `-nodisp` | Without a window | The player has none | not needed |
| `-video_bg` from 9.0 | What lies behind a film that one can see through | The pictures come with their transparency | not needed |
| `-enable_vulkan` from 7.1 | Draws with Vulkan | The program draws | not needed |
| `-vulkan_params` from 7.1 | Settings for it | The program draws | not needed |
| `-seek_interval` | How far the arrow keys go | Keys are the program's own | not needed |
| `-exitonkeydown` | Ends at any key | Keys are the program's own | not needed |
| `-exitonmousedown` | Ends at a click | Keys are the program's own | not needed |
| `-autoexit` | Ends with the film | `status` of [`Player::state`](../ffmpeg_player/API.md#polling-all-non-blocking) says when it is over | not needed |
