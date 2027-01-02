# ffmpeg: every public type and function

<!-- Written from src/ by `pionc run packages/aio/e2e/docs -- write`. Do not edit it here. -->

How they work together, with examples: [README.md](README.md), [中文说明](README.zh.md).

## What there is

- **[Errors](#errors)**
  - Types: [`FfmpegError`](#ffmpegerror)
  - `FfmpegError`: [`status`](#ffmpegerrorstatus), [`message`](#ffmpegerrormessage)

- **[Codes in `FfmpegError::Other`](#codes-in-ffmpegerrorother)**
  - Constants: [`LIBRARY_VERSION`](#library_version), [`BAD_COVER`](#bad_cover), [`NO_DEPTH`](#no_depth), [`NO_PASSES`](#no_passes), [`OUTPUT_FULL`](#output_full), [`NO_FONT`](#no_font), [`NO_TEXT`](#no_text), [`FEED_TIMEOUT`](#feed_timeout), [`FEED_FAILED`](#feed_failed), [`FEED_CLOSED`](#feed_closed), [`NET_NO_PROTOCOL`](#net_no_protocol), [`NET_NOT_ALLOWED`](#net_not_allowed), [`NET_TIMEOUT`](#net_timeout), [`NET_CANCELLED`](#net_cancelled), [`NET_UNVERIFIED`](#net_unverified), [`NET_UNGUARDED`](#net_unguarded), [`INDEX_LAST`](#index_last), [`OUTPUT_FAILED`](#output_failed), [`DASH_REFUSED`](#dash_refused), [`SCRIPT_REFUSED`](#script_refused), [`NO_DEVICES`](#no_devices), [`DEVICE_MODE`](#device_mode), [`DEVICE_SILENT`](#device_silent), [`DEVICE_GONE`](#device_gone), [`NO_ACCESS`](#no_access), [`NO_CAPTURE`](#no_capture), [`NO_PURPOSE`](#no_purpose), [`COPY_CONTAINER`](#copy_container), [`COPY_EMPTY`](#copy_empty), [`COPY_NO_TIMES`](#copy_no_times), [`COPY_MP4_ONLY`](#copy_mp4_only), [`COPY_HIDE_LATER`](#copy_hide_later), [`COPY_EDITS`](#copy_edits), [`COPY_NO_KEYFRAME`](#copy_no_keyframe), [`JOIN_STREAM`](#join_stream-join_codec-join_video-join_color-join_rotation-join_audio-join_header), [`JOIN_CODEC`](#join_stream-join_codec-join_video-join_color-join_rotation-join_audio-join_header), [`JOIN_VIDEO`](#join_stream-join_codec-join_video-join_color-join_rotation-join_audio-join_header), [`JOIN_COLOR`](#join_stream-join_codec-join_video-join_color-join_rotation-join_audio-join_header), [`JOIN_ROTATION`](#join_stream-join_codec-join_video-join_color-join_rotation-join_audio-join_header), [`JOIN_AUDIO`](#join_stream-join_codec-join_video-join_color-join_rotation-join_audio-join_header), [`JOIN_HEADER`](#join_stream-join_codec-join_video-join_color-join_rotation-join_audio-join_header), [`JOIN_OPEN_GOP`](#join_open_gop), [`INPUT_REFUSED`](#input_refused), [`INPUT_OPTION`](#input_option), [`INPUT_FORMAT`](#input_format), [`BSF_REFUSED`](#bsf_refused), [`BSF_MISSING`](#bsf_missing), [`BSF_OPTION`](#bsf_option), [`BSF_STREAM`](#bsf_stream), [`BSF_FAILED`](#bsf_failed), [`COMMAND_TARGET`](#command_target), [`COMMAND_VALUE`](#command_value), [`NO_BITMAPS`](#no_bitmaps), [`NO_CANVAS`](#no_canvas), [`NO_CAPTIONS`](#no_captions), [`CAPTIONS_708`](#captions_708), [`OUTLET_FULL`](#outlet_full), [`OUTLET_CLOSED`](#outlet_closed), [`OUTLET_BROKEN`](#outlet_broken), [`DISPOSITION_NAME`](#disposition_name), [`DISPOSITION_STREAM`](#disposition_stream), [`DISPOSITION_FORMAT`](#disposition_format), [`ATTACHMENT_REFUSED`](#attachment_refused), [`ATTACHMENT_LIMIT`](#attachment_limit), [`SURFACES_HELD`](#surfaces_held), [`INPUT_CUT`](#input_cut)

- **[The FFmpeg build](#the-ffmpeg-build)**
  - Types: [`LogLevel`](#loglevel)
  - Functions: [`version`](#version), [`license`](#license), [`has_encoder`](#has_encoder), [`has_decoder`](#has_decoder), [`has_protocol`](#has_protocol), [`load_openh264`](#load_openh264), [`set_log_level`](#set_log_level)

- **[Reading: files, bytes, feeds and parts](#reading-files-bytes-feeds-and-parts)**
  - Types: [`Hdr`](#hdr), [`Hardware`](#hardware), [`SampleFormat`](#sampleformat), [`Pixels`](#pixels), [`Transfer`](#transfer), [`Light`](#light), [`Screen`](#screen), [`ReadOptions`](#readoptions), [`StreamKind`](#streamkind), [`StreamInfo`](#streaminfo), [`ProgramInfo`](#programinfo), [`MediaInfo`](#mediainfo), [`Chapter`](#chapter), [`VideoFrame`](#videoframe), [`AudioFrame`](#audioframe), [`Frame`](#frame), [`Reader`](#reader), [`Network`](#network), [`Cancel`](#cancel), [`Feed`](#feed), [`FeedRange`](#feedrange), [`DeviceSource`](#devicesource), [`CaptureStats`](#capturestats), [`Bell`](#bell), [`Parts`](#parts), [`PartsWaiting`](#partswaiting), [`VideoDiscard`](#videodiscard)
  - Functions: [`read_options`](#read_options), [`network`](#network-1), [`cover`](#cover), [`probe`](#probe), [`picture_at`](#picture_at)
  - `ProgramInfo`: [`tag`](#programinfotag)
  - `StreamInfo`: [`tag`](#streaminfotag)
  - `MediaInfo`: [`tag`](#mediainfotag)
  - `Reader`: [`open`](#readeropen), [`open_bytes`](#readeropen_bytes), [`open_imm`](#readeropen_imm), [`open_feed`](#readeropen_feed), [`open_url`](#readeropen_url), [`open_parts`](#readeropen_parts), [`open_devices`](#readeropen_devices), [`capture_stats`](#readercapture_stats), [`end_capture`](#readerend_capture), [`clock_us`](#readerclock_us), [`cover`](#readercover), [`info`](#readerinfo), [`read_frame`](#readerread_frame), [`read_from`](#readerread_from), [`uses_hardware`](#readeruses_hardware), [`seek`](#readerseek), [`set_video_skip_before`](#readerset_video_skip_before), [`take_skipped_video`](#readertake_skipped_video), [`set_video_discard`](#readerset_video_discard), [`seek_keyframe_after`](#readerseek_keyframe_after), [`close`](#readerclose)
  - `Cancel`: [`new`](#cancelnew), [`cancel`](#cancelcancel), [`close`](#cancelclose)
  - `Feed`: [`new`](#feednew), [`next`](#feednext), [`give`](#feedgive), [`fail`](#feedfail), [`close`](#feedclose)
  - `Bell`: [`new`](#bellnew), [`ring`](#bellring), [`wait`](#bellwait), [`now_ms`](#bellnow_ms), [`close`](#bellclose)
  - `Parts`: [`new`](#partsnew), [`give`](#partsgive), [`waiting`](#partswaiting-1), [`end`](#partsend), [`fail`](#partsfail), [`close`](#partsclose)

- **[Writing: files, tags, subtitles and pictures](#writing-files-tags-subtitles-and-pictures)**
  - Types: [`VideoConfig`](#videoconfig), [`AudioConfig`](#audioconfig), [`Writer`](#writer), [`Metadata`](#metadata), [`Cue`](#cue), [`SubtitlesConfig`](#subtitlesconfig), [`WriterConfig`](#writerconfig)
  - Functions: [`video_config`](#video_config), [`audio_config`](#audio_config), [`metadata`](#metadata-1), [`cue`](#cue-1), [`subtitles_config`](#subtitles_config), [`writer_config`](#writer_config), [`encode_image`](#encode_image)
  - `Writer`: [`create`](#writercreate), [`open`](#writeropen), [`open_url`](#writeropen_url), [`open_memory`](#writeropen_memory), [`measure`](#writermeasure), [`write_video`](#writerwrite_video), [`write_video_at`](#writerwrite_video_at), [`write_audio`](#writerwrite_audio), [`finish`](#writerfinish), [`finish_bytes`](#writerfinish_bytes), [`close`](#writerclose)

- **[Filter graphs](#filter-graphs)**
  - Types: [`FilterInput`](#filterinput), [`FilterOutput`](#filteroutput), [`Filtered`](#filtered), [`AnyFiltered`](#anyfiltered), [`Missing`](#missing), [`MissingText`](#missingtext), [`FontUsed`](#fontused), [`Filter`](#filter)
  - Functions: [`video_input`](#video_input), [`audio_input`](#audio_input), [`filter_path`](#filter_path)
  - `Filter`: [`open`](#filteropen), [`output`](#filteroutput-1), [`send`](#filtersend), [`end`](#filterend), [`receive`](#filterreceive), [`receive_any`](#filterreceive_any), [`close_output`](#filterclose_output), [`notes`](#filternotes), [`note`](#filternote), [`missing_text`](#filtermissing_text), [`fonts`](#filterfonts), [`close`](#filterclose)

- **[Copying without encoding, and subtitles as text](#copying-without-encoding-and-subtitles-as-text)**
  - Types: [`Source`](#source), [`Clip`](#clip), [`TranscodeHardware`](#transcodehardware), [`Track`](#track), [`Streams`](#streams), [`CopyProgress`](#copyprogress), [`Remuxer`](#remuxer)
  - Functions: [`clip`](#clip-1), [`track`](#track-1), [`remux`](#remux), [`read_subtitles`](#read_subtitles), [`write_subtitles`](#write_subtitles), [`keyframes`](#keyframes), [`keyframe_before`](#keyframe_before)
  - `Remuxer`: [`create`](#remuxercreate), [`starts`](#remuxerstarts), [`streams`](#remuxerstreams), [`step`](#remuxerstep), [`close`](#remuxerclose)

- **[Saying what an input is](#saying-what-an-input-is)**
  - Types: [`Input`](#input)
  - Functions: [`input`](#input-1), [`raw_video`](#raw_video), [`raw_audio`](#raw_audio)

- **[Changing packets while copying](#changing-packets-while-copying)**
  - Functions: [`has_bsf`](#has_bsf)

- **[Changing a filter while it runs](#changing-a-filter-while-it-runs)**
  - `Filter`: [`command`](#filtercommand)

- **[Subtitles that are pictures](#subtitles-that-are-pictures)**
  - Types: [`BitmapSubtitle`](#bitmapsubtitle), [`SubtitleRect`](#subtitlerect), [`SubtitleReader`](#subtitlereader)
  - `SubtitleReader`: [`open`](#subtitlereaderopen), [`open_feed`](#subtitlereaderopen_feed), [`next`](#subtitlereadernext), [`seek`](#subtitlereaderseek), [`close`](#subtitlereaderclose)
  - `Filter`: [`send_subtitle`](#filtersend_subtitle)

- **[Closed captions](#closed-captions)**
  - Types: [`Captions`](#captions)
  - Functions: [`read_captions`](#read_captions)

- **[Output while it is made](#output-while-it-is-made)**
  - Types: [`Outlet`](#outlet), [`PieceKind`](#piecekind), [`OutletPiece`](#outletpiece), [`Taken`](#taken), [`OutletWaiting`](#outletwaiting)
  - `Outlet`: [`new`](#outletnew), [`next`](#outletnext), [`waiting`](#outletwaiting-1), [`close`](#outletclose)
  - `Writer`: [`open_outlet`](#writeropen_outlet)

- **[Marks, attachments and timecode](#marks-attachments-and-timecode)**
  - Types: [`Attachment`](#attachment), [`AttachmentInfo`](#attachmentinfo)
  - Functions: [`attachment`](#attachment-1), [`attachments`](#attachments), [`read_attachment`](#read_attachment)
  - `Reader`: [`attachments`](#readerattachments), [`read_attachment`](#readerread_attachment)

- **[Streaming packet and frame inspection](#streaming-packet-and-frame-inspection)**
  - Types: [`PacketInfo`](#packetinfo), [`PictureType`](#picturetype), [`FrameInfo`](#frameinfo), [`PacketReader`](#packetreader), [`FrameReader`](#framereader)
  - `PacketReader`: [`open`](#packetreaderopen), [`info`](#packetreaderinfo), [`clock_us`](#packetreaderclock_us), [`codec_data`](#packetreadercodec_data), [`packets_read`](#packetreaderpackets_read), [`next`](#packetreadernext), [`close`](#packetreaderclose)
  - `FrameReader`: [`open`](#framereaderopen), [`info`](#framereaderinfo), [`clock_us`](#framereaderclock_us), [`packets_read`](#framereaderpackets_read), [`frames_read`](#framereaderframes_read), [`next`](#framereadernext), [`close`](#framereaderclose)

- **[From films to films](#from-films-to-films)**
  - Types: [`Output`](#output), [`Transcoder`](#transcoder)
  - Functions: [`output`](#output-1), [`transcode`](#transcode), [`measure`](#measure)
  - `Transcoder`: [`open`](#transcoderopen), [`open_url`](#transcoderopen_url), [`measure`](#transcodermeasure), [`step`](#transcoderstep), [`stop`](#transcoderstop), [`missing_text`](#transcodermissing_text), [`fonts`](#transcoderfonts), [`hardware`](#transcoderhardware), [`close`](#transcoderclose), [`run`](#transcoderrun)

- **[Pictures that stay in the video hardware's memory](#pictures-that-stay-in-the-video-hardwares-memory)**
  - Types: [`Decoded`](#decoded), [`Step`](#step), [`Surface`](#surface), [`PixelBuffer`](#pixelbuffer)
  - `PixelBuffer`: [`ptr`](#pixelbufferptr)
  - `Reader`: [`read_decoded`](#readerread_decoded), [`read_step`](#readerread_step), [`read_passed`](#readerread_passed), [`surfaces_held`](#readersurfaces_held)
  - `Surface`: [`with_pixel_buffer`](#surfacewith_pixel_buffer), [`rgba`](#surfacergba), [`close`](#surfaceclose)

- **[Reading sound ahead of pictures](#reading-sound-ahead-of-pictures)**
  - Types: [`NextSound`](#nextsound)
  - `Reader`: [`read_sound`](#readerread_sound), [`recording`](#readerrecording)

- **[cut](#cut)**
  - Types: [`Remuxed`](#remuxed)
  - Functions: [`remux_keep_cut`](#remux_keep_cut)

- **[keyframes](#keyframes-1)**
  - Types: [`Keyframes`](#keyframes-2)

- **[list](#list)**
  - Functions: [`demuxers`](#demuxers), [`muxers`](#muxers), [`filters`](#filters), [`pixel_formats`](#pixel_formats), [`sample_formats`](#sample_formats), [`channel_layouts`](#channel_layouts), [`hwaccels`](#hwaccels), [`dispositions`](#dispositions), [`colors`](#colors)

- **[live](#live)**
  - Types: [`CopyTo`](#copyto)
  - `Remuxer`: [`create_outlet`](#remuxercreate_outlet), [`open_url`](#remuxeropen_url), [`stop`](#remuxerstop)

## What the errors mean

What can fail returns `Result[.., FfmpegError]`. `message()` describes any of them in words, `status()` gives its number.

| | What it means |
| --- | --- |
| `BadHandle` | `close` was called on it, on this copy or another. Open a new one |
| `TableFull` | 1,024 are open at once, all kinds together (readers, writers, filters, remuxers, feeds, ...). Close those that are done with: nothing closes by itself |
| `BadArg` | An argument that cannot be: a negative size, a `Bytes` of the wrong length, options that exclude each other. The comment of the function says what else it takes for one |
| `NoStream` | The input has none of the streams asked for, or the writer was opened without the one that is written to |
| `NoCodec` | This build of FFmpeg has no such decoder or encoder; `message()` names it. `has_decoder` and `has_encoder` tell beforehand |
| `Limit` | Too large: a picture above 2^28 pixels or 65,535 on a side, a graph of more than 1024 filters, or a copy for which more than 64 MiB would have to wait in memory |
| `Finished` | The writer is finished, or an earlier call on it failed. Only `close` is left |
| `BadOption` | The encoder or container has no option of that name, or it cannot have that value |
| `NoMemory` | The system gave no memory |
| `NotFound` | There is no such file |
| `InvalidData` | The input is damaged, or no media file. After it `read_frame` can be called again, and goes on behind the damage |
| `FilterRefused` | The graph names a filter, an option or a file that is not allowed. The README says [what is](README.md#safety) |
| `NoFilter` | This build of FFmpeg has no such filter |
| `BadFilterOption` | The filter has no such option |
| `BadGraph` | The graph is malformed, has a loop, does not use every input once, or leaves other ends open than its outputs |
| `Other` | Everything else, as a number: one of the [constants below](#codes-in-ffmpegerrorother), or FFmpeg's own code (`AVERROR`) |

## Errors

### `FfmpegError`

```pion
pub enum FfmpegError {
  /// The handle is closed.
  BadHandle
  /// 1,024 readers and writers are open.
  TableFull
  BadArg
  /// The input has none of the requested streams, or the writer was opened without that one.
  NoStream
  /// This FFmpeg build has no such decoder or encoder: `message` names it, and says for `libsvtav1` which build has it.
  NoCodec
  /// A picture above 2^28 pixels or 65,535 on a side.
  Limit
  /// The writer is finished, or an earlier call on it failed.
  Finished
  /// An encoder or container option that is unknown or cannot take the given value.
  BadOption
  NoMemory
  NotFound
  /// The input is damaged or no media file. After `read_frame`, the next call goes on behind it.
  InvalidData
  /// The graph names a filter, an option or a file that is not allowed: one that opens files the
  /// caller did not list, devices, codecs or libraries, that waits for a time of day, or that changes other filters while they run.
  FilterRefused
  /// This FFmpeg build has no such filter.
  NoFilter
  /// The filter has no such option.
  BadFilterOption
  /// The graph is malformed, does not use every input once, or has a loop; or what it leaves open is not one output,
  /// nor those that `outputs` names.
  BadGraph
  Other(Int)
}
```

Why a call failed. `Other` carries FFmpeg's own code (`AVERROR`), which `message` describes.

### `FfmpegError::status`

```pion
pub fn FfmpegError::status(self : FfmpegError) -> Int
```

The native status code of this error.

### `FfmpegError::message`

```pion
pub fn FfmpegError::message(self : FfmpegError) -> String
```

What went wrong, in words, with FFmpeg's own reason where it gave one: ask on the thread that got the error, before the next call. Of a refused connection it names the protocol, as long as that was the last one refused on this thread.

## Codes in `FfmpegError::Other`

### `LIBRARY_VERSION`

```pion
pub let LIBRARY_VERSION : Int = -10010
```

Code in `FfmpegError::Other` when an FFmpeg library has another major version than the headers this program was built with: nothing can be opened. `message` names the library and both versions. Usually another dependency's `search_paths` made the program link a different FFmpeg.

### `BAD_COVER`

```pion
pub let BAD_COVER : Int = -10011
```

Code in `FfmpegError::Other` when `Metadata.cover` is no JPEG or PNG file.

### `NO_DEPTH`

```pion
pub let NO_DEPTH : Int = -10013
```

Code in `FfmpegError::Other` when `VideoConfig.transfer` is HDR and the encoder, or the `pixel_format` named, has less than 10 bits a colour.

### `NO_PASSES`

```pion
pub let NO_PASSES : Int = -10014
```

Code in `FfmpegError::Other` when an encoder cannot work in two passes (`Writer::measure`).

### `OUTPUT_FULL`

```pion
pub let OUTPUT_FULL : Int = -10024
```

Code in `FfmpegError::Other` when `Filter::receive` cannot go on, because more than 256 MiB of frames wait in the other outputs. Take them, or close those outputs.

### `NO_FONT`

```pion
pub let NO_FONT : Int = -10027
```

Code in `FfmpegError::Other` when `subtitles` or `ass` has text to draw and there is no font at all, where the `ffmpeg` command makes a film without it and calls that a success. From `transcode` and `measure` also when no font has a letter of it, which the command draws as a box. `message` says how to get one.

### `NO_TEXT`

```pion
pub let NO_TEXT : Int = -10012
```

Subtitles that are pictures (PGS, DVD, DVB), or that nothing here can read as text.

### `FEED_TIMEOUT`

```pion
pub let FEED_TIMEOUT : Int = -10051
```

Codes in `FfmpegError::Other` of a reader with a `Feed` or `Parts`. Nothing came for their timeout.

### `FEED_FAILED`

```pion
pub let FEED_FAILED : Int = -10052
```

`Feed::fail` or `Parts::fail` was called.

### `FEED_CLOSED`

```pion
pub let FEED_CLOSED : Int = -10053
```

`Feed::close` or `Parts::close` was called while the reader still needed something.

### `NET_NO_PROTOCOL`

```pion
pub let NET_NO_PROTOCOL : Int = -10061
```

Codes in `FfmpegError::Other` of `open_url`. This FFmpeg build lacks a protocol of the list; `message` names it, here and in the next one.

### `NET_NOT_ALLOWED`

```pion
pub let NET_NOT_ALLOWED : Int = -10062
```

The address, or one that it leads to, needs a protocol that is not on the list.

### `NET_TIMEOUT`

```pion
pub let NET_TIMEOUT : Int = -10063
```

Nothing came of it within `Network.timeout_ms`.

### `NET_CANCELLED`

```pion
pub let NET_CANCELLED : Int = -10064
```

`Cancel::cancel` was called.

### `NET_UNVERIFIED`

```pion
pub let NET_UNVERIFIED : Int = -10065
```

This FFmpeg cannot check certificates, or not whom they are for: nothing is wrong with the server's. `message` says what helps.

### `NET_UNGUARDED`

```pion
pub let NET_UNGUARDED : Int = -10066
```

This FFmpeg would open what a playlist of this kind names without asking the list; `message` says what to do.

### `INDEX_LAST`

```pion
pub let INDEX_LAST : Int = -10070
```

Code in `FfmpegError::Other` of an MP4 or MOV whose index lies at its end, where the input cannot go back from there: a server that gives no ranges (`python3 -m http.server` is one), a pipe, `Parts`. It opens, and `info` says what the index does (of H.263 and MPEG-4 Part 2 not the size, which is 0), but the pictures and the sound went by before the index came, so whatever reads them fails with this. Download the file first, or have the index put in front: `index_first` here, `-movflags +faststart` with the `ffmpeg` command.

### `OUTPUT_FAILED`

```pion
pub let OUTPUT_FAILED : Int = -10069
```

Code in `FfmpegError::Other` of a writer to `tee`, one of whose outputs failed, when it was opened or later. `message` says which one and why, without the name, the password or the key of a stream in its address.

### `DASH_REFUSED`

```pion
pub let DASH_REFUSED : Int = -10067
```

Codes in `FfmpegError::Other` of a file that no reader opens. A DASH manifest, with an FFmpeg before 8.0: some of those versions connect to whatever a manifest names, also when it is a local file. `ffmpeg_stream` plays DASH; `Reader::open_url` opens a manifest that the program trusts, as `message` says.

### `SCRIPT_REFUSED`

```pion
pub let SCRIPT_REFUSED : Int = -10068
```

An AviSynth script, with any FFmpeg: to open it is to run it.

### `NO_DEVICES`

```pion
pub let NO_DEVICES : Int = -10121
```

Codes in `FfmpegError::Other` of cameras, microphones and screens. This FFmpeg has no such kind of device, or the package `ffmpeg_devices` did not open it.

### `DEVICE_MODE`

```pion
pub let DEVICE_MODE : Int = -10122
```

The device does not give that size, rate or number of channels.

### `DEVICE_SILENT`

```pion
pub let DEVICE_SILENT : Int = -10123
```

It gave nothing for longer than `DeviceSource.silent_us`.

### `DEVICE_GONE`

```pion
pub let DEVICE_GONE : Int = -10124
```

It was unplugged, or ended by itself.

### `NO_ACCESS`

```pion
pub let NO_ACCESS : Int = -10125
```

The system does not let this program at it; `message` says where to change that.

### `NO_CAPTURE`

```pion
pub let NO_CAPTURE : Int = -10126
```

Nothing here can: another system, or a screen of Wayland.

### `NO_PURPOSE`

```pion
pub let NO_PURPOSE : Int = -10127
```

macOS: the app's `Info.plist` does not say what it wants the camera or the microphone for.

### `COPY_CONTAINER`

```pion
pub let COPY_CONTAINER : Int = -10041
```

Codes in `FfmpegError::Other` when streams cannot be copied; `message` describes each. The output container cannot hold a chosen stream, or a cover.

### `COPY_EMPTY`

```pion
pub let COPY_EMPTY : Int = -10042
```

Nothing of the input lies in the clip's range; or a file of nothing but subtitles has none that shows text.

### `COPY_NO_TIMES`

```pion
pub let COPY_NO_TIMES : Int = -10043
```

The input's packets lack the times a copy needs (raw streams, MPEG-4 and MPEG-2 with B-frames in AVI).

### `COPY_MP4_ONLY`

```pion
pub let COPY_MP4_ONLY : Int = -10044
```

`Clip.hide_before_start` or `index_first` with an output that is neither MP4 nor MOV.

### `COPY_HIDE_LATER`

```pion
pub let COPY_HIDE_LATER : Int = -10045
```

`Clip.hide_before_start` of a clip after the first: only the beginning of a file can be hidden.

### `COPY_EDITS`

```pion
pub let COPY_EDITS : Int = -10046
```

An MP4/MOV edit list hides pictures inside the copied range (or steps backward across edits) in a way that cannot be preserved without re-encoding — including when `Transcoder` copies a hidden opening into a container other than MP4 or MOV. Reported from `step` / `run` when the copy reaches that place (which can be late in a long film); the unfinished file is removed.

### `COPY_NO_KEYFRAME`

```pion
pub let COPY_NO_KEYFRAME : Int = -10047
```

A video shows pictures in a clip but has no keyframe there to begin with, so a copy would leave it out. Reported from `step` / `run` at the end of that clip; the unfinished file is removed. What helps: `Clip.hide_before_start` (the first clip of an MP4 or MOV), another start or end, `Streams::Only` without that stream, or encoding it. A copy of an address and one that `stop` ends keep what came.

### `JOIN_STREAM`, `JOIN_CODEC`, `JOIN_VIDEO`, `JOIN_COLOR`, `JOIN_ROTATION`, `JOIN_AUDIO`, `JOIN_HEADER`

```pion
pub let JOIN_STREAM : Int = -10031
pub let JOIN_CODEC : Int = -10032
pub let JOIN_VIDEO : Int = -10033
pub let JOIN_COLOR : Int = -10034
pub let JOIN_ROTATION : Int = -10035
pub let JOIN_AUDIO : Int = -10036
pub let JOIN_HEADER : Int = -10037
```

A clip cannot follow the first one in one file: it lacks a stream, or differs in its codec, picture size or format, colour tags, rotation, sound format, or codec headers.

### `JOIN_OPEN_GOP`

```pion
pub let JOIN_OPEN_GOP : Int = -10038
```

A clip after the first would start at an open GOP's keyframe (H.264 and HEVC): pictures behind it would decode wrongly. As the first clip it is fine.

### `INPUT_REFUSED`

```pion
pub let INPUT_REFUSED : Int = -10081
```

An option or format that opens other files, connects, or was not looked at. `message()` says why, and what to do instead.

### `INPUT_OPTION`

```pion
pub let INPUT_OPTION : Int = -10082
```

The format has no such option, the option cannot have that value, or one is missing that the data does not say.

### `INPUT_FORMAT`

```pion
pub let INPUT_FORMAT : Int = -10083
```

This FFmpeg build has no format of that name, or it is none for this source.

### `BSF_REFUSED`

```pion
pub let BSF_REFUSED : Int = -10071
```

`FfmpegError::Other` with this code: a bitstream filter that is not one of those allowed. After this one and the next four, `message()` names the filter, and the option or stream, as long as the same thread had no newer such error.

### `BSF_MISSING`

```pion
pub let BSF_MISSING : Int = -10072
```

This FFmpeg build has no such bitstream filter (`has_bsf`).

### `BSF_OPTION`

```pion
pub let BSF_OPTION : Int = -10073
```

The bitstream filter has no such option, or it cannot have that value.

### `BSF_STREAM`

```pion
pub let BSF_STREAM : Int = -10074
```

No copied stream is the one named, or the bitstream filter does not take it: another codec, or damaged headers.

### `BSF_FAILED`

```pion
pub let BSF_FAILED : Int = -10075
```

The bitstream filter failed on a packet, left nothing of the stream, or gave times that no file can have.

### `COMMAND_TARGET`

```pion
pub let COMMAND_TARGET : Int = -10025
```

Code in `FfmpegError::Other`: no filter of the graph has the name that `Filter::command` was given, or several have.

### `COMMAND_VALUE`

```pion
pub let COMMAND_VALUE : Int = -10026
```

Code in `FfmpegError::Other`: the option cannot have the value that `Filter::command` was given, or not while the graph runs.

### `NO_BITMAPS`

```pion
pub let NO_BITMAPS : Int = -10015
```

Code in `FfmpegError::Other` for subtitles that are text (`read_subtitles` reads those).

### `NO_CANVAS`

```pion
pub let NO_CANVAS : Int = -10016
```

Code in `FfmpegError::Other` when nothing in the input says how large the picture is that the places of subtitles belong to: neither they nor a video beside them.

### `NO_CAPTIONS`

```pion
pub let NO_CAPTIONS : Int = -10017
```

Code in `FfmpegError::Other`: there are no closed captions, or none in the channel asked for.

### `CAPTIONS_708`

```pion
pub let CAPTIONS_708 : Int = -10018
```

Code in `FfmpegError::Other`: there are closed captions, but only in the form of CEA-708, which FFmpeg does not read.

### `OUTLET_FULL`

```pion
pub let OUTLET_FULL : Int = -10091
```

As much waited as may, and nobody took any for the outlet's `timeout_ms`.

### `OUTLET_CLOSED`

```pion
pub let OUTLET_CLOSED : Int = -10092
```

To the writer, and to a `next` that was waiting: `Outlet::close` was called.

### `OUTLET_BROKEN`

```pion
pub let OUTLET_BROKEN : Int = -10093
```

To whoever takes: the writer failed, or was closed before `finish`. There is no more.

### `DISPOSITION_NAME`

```pion
pub let DISPOSITION_NAME : Int = -10085
```

`FfmpegError::Other` with this code: FFmpeg has no disposition of that name, or it is one that cannot be given (`attached_pic`: use `Metadata.cover`). After this one and the next four, `message()` names the disposition, stream or attachment, as long as the same thread had no newer such error.

### `DISPOSITION_STREAM`

```pion
pub let DISPOSITION_STREAM : Int = -10086
```

The new file has no stream like the one that the dispositions are for.

### `DISPOSITION_FORMAT`

```pion
pub let DISPOSITION_FORMAT : Int = -10087
```

The container does not keep that disposition for such a stream, or not beside another one that it has. FFmpeg's command leaves it out without a word.

### `ATTACHMENT_REFUSED`

```pion
pub let ATTACHMENT_REFUSED : Int = -10088
```

An attachment without a name, without data, or whose type its name does not tell; or the container holds none.

### `ATTACHMENT_LIMIT`

```pion
pub let ATTACHMENT_LIMIT : Int = -10089
```

More than 256 MiB or 1000 attachments for one file, those of the inputs included; or, for `read_attachment`, one larger than `max_bytes`.

### `SURFACES_HELD`

```pion
pub let SURFACES_HELD : Int = -10131
```

Code in `FfmpegError::Other` of `Reader::read_decoded`: as many pictures are held as `ReadOptions.surfaces` allows. The one that is due is not lost: close another one and call again.

### `INPUT_CUT`

```pion
pub let INPUT_CUT : Int = -10084
```

`FfmpegError::Other` with this code: the input breaks off before its end. A `Reader` first gives every picture and all sound that is whole, then this error in place of `None`, and again at each further call; after a `seek` it reads on. `remux` and `Remuxer` write nothing, unless they are told to keep what is there: `keep_cut`. Only what is needed has to be there: a clip that ends before that place is copied, and so are streams that are whole.

Data without a header is also refused with it when there is none at all. Of such a file, bytes or a `Feed` it is known when it is opened; of `Parts` and a pipe only at the end.

Nobody can tell this of MPEG-TS and of Matroska that does not say how long it is: they end there as if they were whole. The README lists the formats. After this code and the next three, `message()` says what is wrong, as long as the same thread had no newer such error.

## The FFmpeg build

### `version`

```pion
pub fn version() -> String
```

Version of the linked FFmpeg (for example `7.1.1`).

### `license`

```pion
pub fn license() -> String
```

Licence of the linked FFmpeg build (for example `GPL version 2 or later`), which a program shipped with it has to keep.

### `has_encoder`

```pion
pub fn has_encoder(name : String) -> Bool
```

Whether this FFmpeg build has the encoder of that name (`libx264`, `h264_videotoolbox`, `aac`). Of the FFmpeg that comes along, `h264_nvenc`, `hevc_nvenc` and `av1_nvenc` count only where this machine has a card of NVIDIA that encodes so.

### `has_decoder`

```pion
pub fn has_decoder(name : String) -> Bool
```

Whether this FFmpeg build has the decoder of that name (`h264`, `libdav1d`).

### `has_protocol`

```pion
pub fn has_protocol(name : String) -> Bool
```

Whether this FFmpeg build can read or write with that protocol (`srt`, `rtmps`, `rtsp`, `https`). Either direction is enough. For instance, RTMP needs an FLV demuxer to read or an FLV muxer to write. Opening an address in a direction the build lacks gives `NET_NO_PROTOCOL`. A protocol that may never be listed gives `false` (see `Network.protocols`).

### `load_openh264`

```pion
pub fn load_openh264(path : String) -> Result[Unit, FfmpegError]
```

Uses Cisco's own OpenH264, from an absolute path, in place of the one built into the FFmpeg that comes along: that one has no patent licence from Cisco. On Linux only, and before anything was encoded with it; from then on the encoder `libopenh264` is Cisco's in this process. `InvalidData` when the file is no OpenH264 of the version FFmpeg was built for (2.7), even when another one was loaded before. Loading the same file again is fine; a second OpenH264 is an error, since the encoder would go on using the first. The package neither contains nor downloads it: see `bundled/README.md` for what Cisco's licence asks of a program that does.

### `LogLevel`

```pion
pub enum LogLevel {
  Quiet
  Error
  Warning
  Info
  Debug
}
```

What FFmpeg prints to stderr.

### `set_log_level`

```pion
pub fn set_log_level(level : LogLevel) -> Unit
```

Sets what FFmpeg prints to stderr, for the whole process. Until the first call it is `Quiet`: what went wrong is in the error, and `FfmpegError::message` has FFmpeg's own words for it. Some encoders (SVT-AV1, x265) print by themselves, whatever is set here.

## Reading: files, bytes, feeds and parts

### `Hdr`

```pion
pub enum Hdr {
  /// The colours as they are stored. Shown as SDR they look grey and pale.
  Keep
  /// SDR (BT.709, for sRGB screens): what is dark stays as bright as it was, highlights are squeezed in below white.
  ToSdr
}
```

What becomes of HDR pictures (PQ and HLG: those of phones, films, game consoles).

### `Hardware`

```pion
pub enum Hardware {
  /// FFmpeg's own decoders, on the processor.
  Off
  /// The system's video hardware or a graphics card for every stream it takes, FFmpeg's own decoders for the others and for
  /// the rest of a film in which the hardware fails.
  Auto
}
```

What decodes the pictures.

### `SampleFormat`

```pion
pub enum SampleFormat {
  /// 16-bit integers, 2 bytes each.
  I16
  /// 32-bit floats, 4 bytes each, where full scale is from -1.0 to 1.0. What is louder is kept, not cut off, and
  /// what is quiet is not rounded: for work in several steps, 24-bit recordings and measurements.
  F32
}
```

What a sample of sound is. All are little-endian, those of several channels side by side.

### `Pixels`

```pion
pub enum Pixels {
  /// 8 bits, 4 bytes a pixel.
  Rgba8
  /// 16 bits, 8 bytes a pixel, each colour little-endian from 0 to 65535: for HDR, for 10-bit recordings, and for work
  /// in several steps that would leave steps in a sky.
  Rgba16
}
```

How many bits a colour of a picture has. Four colours make a pixel: red, green, blue, alpha.

### `Transfer`

```pion
pub enum Transfer {
  /// Everything that is not HDR.
  Sdr
  /// HDR10 (SMPTE ST 2084): films, consoles, most televisions.
  Pq
  /// HLG (ARIB STD-B67): phones and broadcast.
  Hlg
}
```

How the numbers of a picture stand for light.

### `Light`

```pion
pub val struct Light {
  /// The brightest pixel of the film, cd/m2 (MaxCLL).
  pub brightest : Int
  /// The brightest of its pictures on average, cd/m2 (MaxFALL).
  pub brightest_average : Int
  /// The screen it was made on.
  pub screen : Option[Screen]
}
```

How bright an HDR film gets: what televisions go by when they fit it to their screen. 0 is not known.

### `Screen`

```pion
pub val struct Screen {
  pub red : (Int, Int)
  pub green : (Int, Int)
  pub blue : (Int, Int)
  pub white : (Int, Int)
  pub max : Int
  pub min : Int
}
```

A screen that a film was made on, as SMPTE ST 2086 and `libx265` count: colours as x and y in steps of 1 / 50000, light in steps of 1 / 10000 cd/m2.

### `ReadOptions`

```pion
pub val struct ReadOptions {
  /// Decode pictures: of `video_stream`, or else of the best video stream.
  pub video : Bool
  /// Decode sound: of `audio_streams`, or else of the best audio stream.
  pub audio : Bool
  /// `StreamInfo.index` of the video stream to take. One that is not there is `NoStream`.
  pub video_stream : Option[Int]
  /// `StreamInfo.index` of each audio stream to take, at most 32, all with the same `sample_rate` and
  /// `channels` below. `read_from` tells which one a frame is of.
  pub audio_streams : ImmArray[Int]
  /// Picture size. 0 is the source's own; with one of them 0, that one keeps the aspect ratio.
  pub width : Int
  pub height : Int
  /// Sample rate (Hz) and channels. 0 is the source's own.
  pub sample_rate : Int
  pub channels : Int
  pub sample_format : SampleFormat
  /// Threads that decode, and at most so many make one large picture RGBA. 0 is automatic; with 1 all is done on the
  /// thread that reads.
  pub threads : Int
  /// Pictures as players show them: turned the way the recording says (phones), mirrored where it says so, and
  /// with square pixels: the side that is too short for that gets longer. The size may be odd, which most encoders
  /// do not take. `width`, `height` and `Reader::info` are then about these: `rotation` is 0. Off, so
  /// that programs which turn pictures by `StreamInfo.rotation` do not turn them twice. A `Surface` is never turned.
  pub upright : Bool
  /// What to make of HDR. Other pictures are the same either way.
  pub hdr : Hdr
  /// `Rgba16` doubles the memory of a picture. To pass HDR on, take it with `hdr: Hdr::Keep`.
  pub pixels : Pixels
  /// `Auto` takes work off the processor, for large pictures above all. Off, since it is not always faster and
  /// the hardware's rounding may differ. `Reader::uses_hardware` tells what came of it.
  pub hardware : Hardware
  /// How many pictures the program may hold at once in the memory of the video hardware: see `Reader::read_decoded`, which
  /// alone gives such. At most 64. 0, the default, is none. `BadArg` without `hardware: Hardware::Auto`, and with what only
  /// RGBA can have: `width`, `height` and `Rgba16`.
  pub surfaces : Int
  /// What the program says of the input: `raw_video`, `raw_audio` or `input`. `None`: FFmpeg finds out.
  pub input : Option[Input]
  /// Whether the decoder applies conformance-window cropping from the bitstream (`-apply_cropping`; `true` by default).
  pub apply_cropping : Bool
}
```

What a reader decodes, and into what.

### `read_options`

```pion
pub fn read_options() -> ReadOptions
```

Both streams, pictures and samples as the source has them, but HDR as SDR.

### `StreamKind`

```pion
pub enum StreamKind {
  Video
  Audio
  Subtitle
  Other
}
```

### `StreamInfo`

```pion
pub val struct StreamInfo {
  pub index : Int
  pub kind : StreamKind
  /// FFmpeg's codec name (`h264`, `aac`).
  pub codec : String
  /// Codec profile name (`High`, `Main 10`, `LC`); empty when unset or unknown.
  pub profile : String
  /// Codec level (`Some(40)` for H.264 4.0); `None` when unset or unknown.
  pub level : Option[Int]
  pub duration_us : Option[Int64]
  pub bit_rate : Int64
  /// Size of the coded picture, before `rotation`; as shown for a reader with `ReadOptions.upright`.
  pub width : Int
  pub height : Int
  pub pixel_format : String
  /// Colour primaries (`bt709`, `bt2020`), transfer (`bt709`, `smpte2084`, `arib-std-b67`),
  /// colour space (`bt709`, `bt2020nc`) and range (`tv`, `pc`); empty when unspecified.
  pub color_primaries : String
  pub color_transfer : String
  pub color_space : String
  pub color_range : String
  /// The source is HDR (PQ or HLG), whatever `ReadOptions.hdr` makes of it.
  pub hdr : Bool
  /// Which kind of HDR that is: for `VideoConfig.transfer`, when pictures read with `Hdr::Keep` are written again.
  pub transfer : Transfer
  /// How bright it gets, for `VideoConfig.light`; `None` when the file does not say. MPEG-TS and bare HEVC files say so
  /// only in their pictures: ask again once the first one was read.
  pub light : Option[Light]
  /// Frames per second as a fraction.
  pub fps_num : Int
  pub fps_den : Int
  /// Shape of one pixel as a fraction (1 / 1 for square ones).
  pub sar_num : Int
  pub sar_den : Int
  /// Clockwise degrees (0..359) to turn the decoded pictures by; phones record this way.
  pub rotation : Int
  /// Mirror left-to-right before applying `rotation`; matches `Surface.mirrored`.
  pub mirrored : Bool
  pub sample_rate : Int
  pub channels : Int
  /// A cover picture, not a video. It is never decoded by `read_frame`.
  pub attached_picture : Bool
  pub is_default : Bool
  /// Codec tag (FourCC) written in the container (`hvc1`, `avc1`, `mp4a`, `XVID`); empty when unset.
  pub codec_tag : String
  /// How the file marks it, by FFmpeg's names: `default`, `forced`, `hearing_impaired`, `original`, `dub`, `comment`, ...
  pub dispositions : ImmArray[String]
  /// What the file says of the stream, as `(name, value)`: `language` (`eng`), `title` and others. `tag` looks one up.
  pub tags : ImmArray[(String, String)]
}
```

One stream of the input. What does not apply to its kind, or is not known, is 0 or empty.

### `ProgramInfo`

```pion
pub val struct ProgramInfo {
  pub id : Int
  pub program_num : Int
  pub streams : ImmArray[Int]
  pub tags : ImmArray[(String, String)]
}
```

A program of a transport stream (MPEG-TS), with the streams that belong to it.

### `ProgramInfo::tag`

```pion
pub fn ProgramInfo::tag(self : ProgramInfo, name : String) -> Option[String]
```

The value of the program's tag `name`, in capitals or not; `None` when it has none.

### `StreamInfo::tag`

```pion
pub fn StreamInfo::tag(self : StreamInfo, name : String) -> Option[String]
```

The value of the tag `name`, in capitals or not; `None` when the stream has none.

### `MediaInfo::tag`

```pion
pub fn MediaInfo::tag(self : MediaInfo, name : String) -> Option[String]
```

The value of the file's own tag `name`, in capitals or not; `None` when it has none.

### `MediaInfo`

```pion
pub struct MediaInfo {
  /// FFmpeg's names of the container (`mov,mp4,m4a,3gp,3g2,mj2`).
  pub format : String
  pub duration_us : Option[Int64]
  pub bit_rate : Int64
  pub streams : Array[StreamInfo]
  /// Index of the streams `read_frame` decodes: of several audio streams the first.
  pub video : Option[Int]
  pub audio : Option[Int]
  /// What the file says of itself, as `(name, value)`: `title`, `artist`, `date`, `location` and others. `tag` looks
  /// one up. Streams have their own.
  pub tags : Array[(String, String)]
  pub chapters : Array[Chapter]
  /// Programs of a transport stream (MPEG-TS); empty for other containers.
  pub programs : Array[ProgramInfo]
}
```

What the input is.

### `Chapter`

```pion
pub struct Chapter {
  pub start_us : Int64
  pub end_us : Int64
  /// Empty when it has none.
  pub title : String
}
```

A part of a recording, in microseconds from its start.

### `VideoFrame`

```pion
pub struct VideoFrame {
  /// When it is shown, from the start of the input.
  pub pts_us : Int64
  /// 0 = unknown.
  pub duration_us : Int64
  pub width : Int
  pub height : Int
  pub rgba : Bytes
}
```

A decoded picture: `width * height * 4` bytes, or `* 8` where `Rgba16` was asked for, rows top-down without padding, alpha 255 where the source has none.

### `AudioFrame`

```pion
pub struct AudioFrame {
  pub pts_us : Int64
  pub duration_us : Int64
  pub sample_rate : Int
  pub channels : Int
  /// Samples per channel.
  pub samples : Int
  pub pcm : Bytes
}
```

Decoded sound, interleaved: `samples * channels * 2` bytes, or `* 4` where `F32` was asked for.

### `Frame`

```pion
pub enum Frame {
  Video(VideoFrame)
  Audio(AudioFrame)
}
```

### `Reader`

```pion
pub val struct Reader
```

An open input. Copies share one native reader.

### `Reader::open`

```pion
pub fn Reader::open(path : String, options : ReadOptions) -> Result[Reader, FfmpegError]
```

Opens the file at `path` and the decoders `options` asks for. A stream that the file does not have is left out; `NoStream` when it has none of them.

### `Reader::open_bytes`

```pion
pub fn Reader::open_bytes(data : Bytes, options : ReadOptions) -> Result[Reader, FfmpegError]
```

`open` on a copy of `data`, for a film in memory that the program may still change. For one that stays as it is there is `open_imm`, which copies nothing.

### `Reader::open_imm`

```pion
pub fn Reader::open_imm(into data : ImmBytesView, options : ReadOptions) -> Result[Reader, FfmpegError]
```

`open` on a film in memory that stays as it is, without a copy: an `ImmBytes`, or a piece of one (`view`). The reader keeps the whole `ImmBytes` until it is closed, also when it reads only a piece. `Bytes::take_imm` makes an `ImmBytes`, and copies when anything else still holds the `Bytes`, such as the `Result` that it came in: so take it within the `match`.

### `Reader::open_feed`

```pion
pub fn Reader::open_feed(feed : Feed, options : ReadOptions) -> Result[Reader, FfmpegError]
```

`open` on an input that the program fetches itself while it is read: from a web server, a store of its own, a device. Another thread has to serve `feed` by then, since this and the calls on the reader wait for what they need; see `Feed`. A feed has one reader ever (`BadArg` for a second one), and is over once that is closed or could not be opened.

### `Reader::open_url`

```pion
pub fn Reader::open_url(url : String, options : ReadOptions, network : Network = network()) -> Result[Reader, FfmpegError]
```

`open` on an address, to which FFmpeg connects by itself: `Reader::open_url("rtsp://...", ffmpeg::read_options())`. `network` says what it may use for that. For addresses that the program trusts, such as its own camera: the list of protocols says nothing of who is asked, so an address of somebody else's could lead into the program's own network. Take a `Feed` for those, or the package `ffmpeg_stream` for HLS and DASH.

`NET_NO_PROTOCOL` when this FFmpeg build lacks a protocol of the list, `NET_NOT_ALLOWED` when the address, a redirect or a playlist asks for one that is not on it, `NET_UNVERIFIED` when this FFmpeg cannot check a certificate. `close` on another thread ends a call that waits for the other side; that call answers `BadHandle`. A connection that broke is an error of the call that found out, and of all later ones, never the end of the film.

### `Network`

```pion
pub val struct Network {
  /// The protocols it may use, those underneath too: `["https", "tls", "tcp"]`. It holds wherever a playlist, a redirect
  /// or `tee` leads. Empty, the address decides: `rtsp` allows rtsp, rtp, udp and tcp; `rtmp` and `http` themselves and
  /// tcp; `rtmps` and `https` themselves, tls and tcp, so that an encrypted address never leads to an open one; `srt`,
  /// `rist` and `udp` themselves. Only protocols of the network can be on it, and `file` where the address is a file of
  /// the program's own that names others; `BadArg` for the rest (`concat`, `subfile`, `data`).
  pub protocols : ImmArray[String]
  /// How long opening may take in all, and after that each call that reads, seeks or writes. Then it fails with
  /// `NET_TIMEOUT`. 0 is no limit, as a listener needs that waits for somebody to call (`srt://:9000?mode=listener`). The
  /// system's look-up of a name cannot be interrupted, neither by this nor by `Cancel` or `close`.
  pub timeout_ms : Int
  /// Options of the protocol and of RTSP, `[("rtsp_transport", "tcp")]`; those of the data go into `ReadOptions.input`, or
  /// `WriterConfig.options`. Certificates are checked, and whom they are
  /// for: `("tls_verify", "0")` stops that, `("ca_file", path)` names other authorities.
  pub options : ImmArray[(String, String)]
  /// Ends the opening from another thread. Later `close` does, or `Remuxer::stop`.
  pub cancel : Option[Cancel]
}
```

What FFmpeg may do to reach an address. Make one with `network`.

### `network`

```pion
pub fn network(
  protocols : ImmArray[String] = [],
  timeout_ms : Int = 10000,
  options : ImmArray[(String, String)] = [],
  cancel : Option[Cancel] = None,
) -> Network
```

The protocols that the address needs, 10 seconds a call, certificates checked.

### `Cancel`

```pion
pub val struct Cancel
```

Lets another thread give up on an `open_url` while it connects. Copies share one.

### `Cancel::new`

```pion
pub fn Cancel::new() -> Result[Cancel, FfmpegError]
```

### `Cancel::cancel`

```pion
pub fn Cancel::cancel(self : Cancel) -> Result[Unit, FfmpegError]
```

What is being opened with it fails with `NET_CANCELLED`, and so does all that is opened with it from now on. What is open already goes on.

### `Cancel::close`

```pion
pub fn Cancel::close(self : Cancel) -> Result[Unit, FfmpegError]
```

Frees it. What is being opened with it goes on.

### `Feed`

```pion
pub val struct Feed
```

An input of a known size that is fetched in the ranges its reader asks for (`Reader::open_feed`). FFmpeg connects to nobody then: the program decides where the bytes come from, who may be asked and how. One thread serves it:

```pion
while true {
  match feed.next() {
    Some(range) => fetch(range.offset, range.length) // calls `feed.give(offset, bytes)` with each piece that comes
    None => break // the reader is closed, or the feed is over for another reason
  }
}
```

The reader never waits for longer than `timeout_ms` without a byte that it asked for. Whatever became of the serving thread, its call then fails with `FEED_TIMEOUT`, and so do all later ones. Copies share one native feed.

### `FeedRange`

```pion
pub val struct FeedRange {
  offset : Int64
  length : Int64
}
```

What the reader wants now: `length` bytes from `offset` on, at most 2 MiB.

### `Feed::new`

```pion
pub fn Feed::new(size : Int64, timeout_ms : Int = 30000) -> Result[Feed, FfmpegError]
```

A feed for an input of `size` bytes. Up to 16 MiB of what came is kept for the way back.

### `Feed::next`

```pion
pub fn Feed::next(self : Feed) -> Option[FeedRange]
```

Waits until the reader wants something. `None` once the feed is over. A range that was not given in full comes again, from where it broke off, so a lost connection needs no more than another try.

### `Feed::give`

```pion
pub fn Feed::give(self : Feed, offset : Int64, data : Bytes) -> Result[Bool, FfmpegError]
```

Bytes of the input from `offset` on, in pieces of any size, each behind the last. `false` when none of them were wanted: the reader went elsewhere or has enough for now. Stop that download and ask `next`. `BadArg` when they lie outside the input, `BadHandle` after `close`.

### `Feed::fail`

```pion
pub fn Feed::fail(self : Feed) -> Result[Unit, FfmpegError]
```

The rest cannot be had. The reader fails with `FEED_FAILED` at once, instead of after the timeout.

### `Feed::close`

```pion
pub fn Feed::close(self : Feed) -> Result[Unit, FfmpegError]
```

Ends every wait on the feed, in `next` and in its reader, on any thread. A reader that needs more after this fails with `FEED_CLOSED`.

### `Reader::open_parts`

```pion
pub fn Reader::open_parts(parts : Parts, options : ReadOptions) -> Result[Reader, FfmpegError]
```

`open` on an input that comes from the first byte to the last, of any size: see `Parts`. `seek` cannot go back on such a reader; it leaves out what ends before that time. `info` knows no duration. Parts have one reader ever, as a feed.

### `DeviceSource`

```pion
pub val struct DeviceSource {
  /// FFmpeg's name of the kind of device: `v4l2`, `x11grab`, `pulse`, `alsa`, `gdigrab`, `dshow`; or `mac-camera`,
  /// `mac-microphone`, `mac-screen`, which `ffmpeg_devices` reads itself.
  pub format : String
  /// Which one, as FFmpeg names it. Neither a path, but for `/dev/video` and a number, nor an address.
  pub id : String
  /// It gives sound, not pictures.
  pub sound : Bool
  /// 0 is what the device likes; a screen needs its size. What it cannot do is `DEVICE_MODE`, never something else
  /// instead.
  pub width : Int
  pub height : Int
  pub fps_num : Int
  pub fps_den : Int
  pub sample_rate : Int
  pub channels : Int
  /// Of screens: draw the mouse pointer, and the corner of the part to take.
  pub cursor : Bool
  pub x : Int
  pub y : Int
  /// Puts the sound that much later than the device says, or earlier.
  pub delay_us : Int64
  /// How long it may give nothing before that is `DEVICE_SILENT`.
  pub silent_us : Int64
}
```

A camera, a microphone or a screen, for `Reader::open_devices`. The package `ffmpeg_devices` makes these.

### `Reader::open_devices`

```pion
pub fn Reader::open_devices(sources : ImmArray[DeviceSource], options : ReadOptions) -> Result[Reader, FfmpegError]
```

`open` on devices: one of pictures, one of sound or one of each, on one clock. For the package `ffmpeg_devices`, which knows what there is and links FFmpeg's `libavdevice`: programs call that one. Without it no device is known here (`NO_DEVICES`). Returns once every device has given something. `read_frame` then waits for what comes, until `end_capture`, `close` or an error.

### `CaptureStats`

```pion
pub val struct CaptureStats {
  /// The moment of time 0, by the system's clock that nobody can set (`CLOCK_MONOTONIC`, Windows'
  /// `QueryPerformanceCounter`), in microseconds: it puts what several readers give in one order.
  pub started_mono_us : Int64
  /// Left out because the program read too slowly and the queue was full. Exact. Silence takes the place of samples.
  pub dropped_frames : Int64
  pub dropped_samples : Int64
  /// Pictures that the device gave as damaged (`v4l2` says so). Exact.
  pub damaged_frames : Int64
  /// By the gaps in the device's times. An estimate for pictures: a camera that takes fewer in the dark counts too.
  pub missing_frames : Int64
  /// Likewise, filled with silence, by the reader's rate. Less than 25 ms at once is made good without a gap, by
  /// stretching what follows, and does not count.
  pub missing_samples : Int64
  /// The other way round: the microphone gave more sound than time went by, and that much was cut out.
  pub surplus_samples : Int64
  /// What went wrong with the camera or the screen, and with the microphone: this says which one `read_frame` failed
  /// for. `None` while nothing did.
  pub video_error : Option[FfmpegError]
  pub audio_error : Option[FfmpegError]
}
```

What a reader of devices has done so far.

### `Reader::capture_stats`

```pion
pub fn Reader::capture_stats(self : Reader) -> Result[CaptureStats, FfmpegError]
```

How much was lost, and when time 0 was. `BadArg` for a reader of anything but devices. Does not wait for a `read_frame` on another thread.

### `Reader::end_capture`

```pion
pub fn Reader::end_capture(self : Reader) -> Result[Unit, FfmpegError]
```

Ends a recording at this moment. `read_frame` still gives what the devices took until now, pictures and sound to the same moment, and then `None`: go on until there, or the last sound is lost, which comes later than the pictures. Returns at once, also while another thread waits in `read_frame`. `BadArg` for a reader of anything but devices.

### `Reader::clock_us`

```pion
pub fn Reader::clock_us(self : Reader) -> Result[Int64, FfmpegError]
```

The time, by the input's own clock, that this reader calls 0. Inputs cut out of one long recording, as the segments of a stream are, can be put in their places by it.

### `Bell`

```pion
pub val struct Bell
```

Wakes threads that wait for one of several things: `Parts` ring theirs, and so may the program. Copies share one native bell.

### `Bell::new`

```pion
pub fn Bell::new() -> Result[Bell, FfmpegError]
```

### `Bell::ring`

```pion
pub fn Bell::ring(self : Bell) -> Result[Unit, FfmpegError]
```

Wakes everyone in `wait`.

### `Bell::wait`

```pion
pub fn Bell::wait(self : Bell, heard : Int64, timeout_ms : Option[Int64]) -> Option[Int64]
```

Waits until it rang more often than `heard` says, at most `timeout_ms` (`None` = no limit), and answers how often that is now. To miss nothing, look at what may have changed between two waits, and give each what the last one answered (0 at first). `None` once it is closed.

### `Bell::now_ms`

```pion
pub fn Bell::now_ms() -> Int64
```

Milliseconds by a clock that is never set back, to tell how long to `wait`. Its 0 means nothing.

### `Bell::close`

```pion
pub fn Bell::close(self : Bell) -> Result[Unit, FfmpegError]
```

Ends every wait. `Parts` with this bell go on without a sound.

### `Parts`

```pion
pub val struct Parts
```

An input that the program brings from the first byte to the last without being asked, in pieces of any size: the segments of a stream, one behind the other (`Reader::open_parts`). Giving never waits, so whoever gives must look at `waiting` to keep the memory within bounds. The reader waits for the next piece, at most `timeout_ms`; then its call and all later ones fail with `FEED_TIMEOUT`. For an input of a known size that can be fetched in ranges, use `Feed`. Copies share one native object.

### `PartsWaiting`

```pion
pub val struct PartsWaiting {
  pieces : Int64
  bytes : Int64
}
```

What was given and is not used up yet.

### `Parts::new`

```pion
pub fn Parts::new(bell : Bell, format : String, timeout_ms : Int = 30000) -> Result[Parts, FfmpegError]
```

`format` is what the pieces make up: "mpegts", "mov" (fragmented MP4, the initialization first), "aac" (ADTS), "mp3", or data without a header ("rawvideo", "s16le", ...), whose reader needs `ReadOptions.input`; `BadArg` for any other. `bell` rings when a piece is used up, and when the reader is closed.

### `Parts::give`

```pion
pub fn Parts::give(self : Parts, data : Bytes) -> Result[Bool, FfmpegError]
```

The next piece, which is copied. `false` when nobody wants it any more: the reader is closed or failed. `BadArg` after `end`, `BadHandle` after `close`. Empty `data` only says that more is on its way: the reader's `timeout_ms` begins anew.

### `Parts::waiting`

```pion
pub fn Parts::waiting(self : Parts) -> Result[PartsWaiting, FfmpegError]
```

### `Parts::end`

```pion
pub fn Parts::end(self : Parts) -> Result[Unit, FfmpegError]
```

That was the last piece.

### `Parts::fail`

```pion
pub fn Parts::fail(self : Parts) -> Result[Unit, FfmpegError]
```

The next piece cannot be had. The reader still gives what came before it, then fails with `FEED_FAILED`.

### `Parts::close`

```pion
pub fn Parts::close(self : Parts) -> Result[Unit, FfmpegError]
```

Ends the wait of its reader, which then fails with `FEED_CLOSED`.

### `Reader::cover`

```pion
pub fn Reader::cover(self : Reader) -> Result[Option[Bytes], FfmpegError]
```

The cover picture (of several the first), a whole JPEG or PNG file as a rule; `None` when there is none.

### `Reader::info`

```pion
pub fn Reader::info(self : Reader) -> Result[MediaInfo, FfmpegError]
```

Describes the container and every stream of it.

### `Reader::read_frame`

```pion
pub fn Reader::read_frame(self : Reader) -> Result[Option[Frame], FfmpegError]
```

Decodes the next frame, video and audio as they come in the input; `None` at the end. After `InvalidData` the next call goes on behind the damage. An input that breaks off ends with `Other(INPUT_CUT)` instead of `None`, behind all that is whole.

### `Reader::read_from`

```pion
pub fn Reader::read_from(self : Reader) -> Result[Option[(Int, Frame)], FfmpegError]
```

`read_frame` for a reader of several audio streams: the index of the stream (`StreamInfo.index`), then the frame.

### `Reader::uses_hardware`

```pion
pub fn Reader::uses_hardware(self : Reader) -> Bool
```

Whether a chip or a graphics card decoded the last picture. `false` before the first one, and where Apple's software did it, as with HEVC on a Mac that has no chip for it (a virtual machine).

### `Reader::seek`

```pion
pub fn Reader::seek(self : Reader, pos_us : Int64) -> Result[Unit, FfmpegError]
```

Moves to `pos_us` from the start. The next picture is the one shown at that time, wherever the keyframes are, and the next sound is the block that holds it. Past the end nothing is left.

### `Reader::set_video_skip_before`

```pion
pub fn Reader::set_video_skip_before(self : Reader, min_pts_us : Option[Int64]) -> Result[Unit, FfmpegError]
```

Drops decoded video frames whose end (`pts_us + duration_us`) is at or before `min_pts_us` before GPU download and colour conversion; `None` clears the threshold. If the final video frame before EOF was skipped, it is still converted and returned at EOF so playback ends on the last picture. Audio frames are unaffected. A seek clears the threshold. On a feed or in joined recordings, so does a picture that starts more than a second before the previous picture ends.

### `Reader::take_skipped_video`

```pion
pub fn Reader::take_skipped_video(self : Reader) -> Result[Int64, FfmpegError]
```

Returns and resets the number of video frames skipped by `set_video_skip_before` since the last call.

### `VideoDiscard`

```pion
pub enum VideoDiscard {
  /// Decode every frame (default).
  Default
  /// Skip non-reference frames (e.g. B-frames) without corrupting reference frames.
  /// VP9 and AV1 have almost no non-reference frames, so this saves little or nothing there; use
  /// `Reader::seek_keyframe_after` directly to catch up on those codecs.
  NonRef
  /// Skip bidirectional (B) frames.
  Bidir
  /// Skip all non-intra frames.
  NonIntra
  /// Skip all frames except keyframes.
  NonKey
  /// Skip all frames.
  All
}
```

Which video frames the decoder itself may skip (`Reader::set_video_discard`, `-discard`).

### `Reader::set_video_discard`

```pion
pub fn Reader::set_video_discard(self : Reader, mode : VideoDiscard) -> Result[Unit, FfmpegError]
```

Controls which video frames the decoder skips inside the codec (`AVCodecContext::skip_frame`). Some codecs (for example VP9 and AV1) have almost no non-reference frames, so `NonRef` saves little or nothing there; use `Reader::seek_keyframe_after` directly. `Reader::seek` resets this to `VideoDiscard::Default`.

### `Reader::seek_keyframe_after`

```pion
pub fn Reader::seek_keyframe_after(self : Reader, min_pts_us : Int64) -> Result[Bool, FfmpegError]
```

Seeks forward directly to the first video keyframe at or after `min_pts_us`, without frame-accurate catch-up. Returns `Ok(true)` if sought, or `Ok(false)` if no keyframe exists at or after `min_pts_us` or the input is not seekable (leaving position unchanged).

### `Reader::close`

```pion
pub fn Reader::close(self : Reader) -> Result[Unit, FfmpegError]
```

Closes the reader; later calls on any copy return `Err(BadHandle)`.

### `cover`

```pion
pub fn cover(path : String) -> Result[Option[Bytes], FfmpegError]
```

The cover picture of the file at `path`: see `Reader::cover`.

### `probe`

```pion
pub fn probe(path : String) -> Result[MediaInfo, FfmpegError]
```

Describes the file at `path` without decoding it.

### `picture_at`

```pion
pub fn picture_at(
  path : String,
  pos_us : Int64,
  width : Int = 0,
  height : Int = 0,
  upright : Bool = false,
) -> Result[Option[VideoFrame], FfmpegError]
```

The picture shown at `pos_us`; with a size, scaled to it, and with `upright` turned as players show it (see `ReadOptions`): what a thumbnail of a phone's video needs. HDR comes as SDR. `None` past the end of the video. To take many from one file, keep a `Reader` and `seek`.

## Writing: files, tags, subtitles and pictures

### `VideoConfig`

```pion
pub struct VideoConfig {
  pub width : Int
  pub height : Int
  /// Frames per second as a fraction (30000 / 1001 for 29.97).
  pub fps_num : Int
  pub fps_den : Int
  /// Pictures keep the times given to `write_video_at`, to 16 us or what the container counts in (a millisecond in
  /// Matroska), instead of going to the nearest frame of the rate. That one still says how long the last picture is
  /// shown and how many to expect for `bit_rate`: give the usual one. MP4, MOV, Matroska, WebM, MPEG-TS, FLV and GIF
  /// can do it, `COPY_CONTAINER` for others, such as AVI.
  pub variable_rate : Bool
  /// Encoder name (`libx264`, `h264_videotoolbox`). Empty: the container's usual one.
  pub encoder : String
  /// What `write_video` gets. With `Rgba16` the encoder takes 10 bits where it can (`libx265`, `libsvtav1`,
  /// `hevc_videotoolbox`). `libx264` can too, but few players and no phone show H.264 with 10 bits: name `yuv420p` for it.
  pub pixels : Pixels
  /// What the pictures are, for the file to say; nothing is converted. `Pq` and `Hlg` are HDR in the colours of BT.2020,
  /// as `Hdr::Keep` reads it. They need an encoder with 10 bits, `NO_DEPTH` otherwise, and `Rgba16` to look like it.
  pub transfer : Transfer
  /// How bright the film gets, for the file to say; nothing is measured. Only with `Pq` or `Hlg` (`BadArg`). Matroska, WebM,
  /// MP4 and MOV keep it; with FFmpeg 7.1 or later the encoders for HEVC and AV1 also write it into the pictures.
  pub light : Option[Light]
  /// `yuv420p` and the like. Empty: 4:2:0 where the encoder has it, else its first one.
  pub pixel_format : String
  /// Bits per second. 0 is the encoder's own default, very low for some (`mpeg4`: 200,000). `libopenh264` and
  /// the encoders of macOS and Windows (`h264_videotoolbox`, `h264_mf`), whose defaults do not go with the size of the
  /// picture, get a quality or a rate that does.
  pub bit_rate : Int64
  /// The file that `Writer::measure` wrote for the same pictures and configuration: this is then the second of two
  /// passes. Empty: there is one.
  pub measured : String
  /// Options of the encoder: `[("crf", "20"), ("preset", "fast")]` for `libx264`.
  pub options : Array[(String, String)]
  /// Where the encoder must place keyframes (in addition to any it chooses). Default: `Keyframes::Auto`.
  pub keyframes : Keyframes
  /// What the file says of the stream, such as `[("title", "Camera 1")]`. Containers keep the names they know.
  pub tags : Array[(String, String)]
  /// Clockwise display rotation (0, 90, 180 or 270) written into the container without re-encoding; matches
  /// `StreamInfo.rotation` and `Surface.rotation`. Only for `Transcoder` with `encoder = "copy"` (`BadArg` on
  /// `Writer` or re-encoding: use a filter or `ReadOptions.upright`). `None` keeps the input's rotation.
  /// Supported containers: MP4, MOV and Matroska (FFmpeg 6.0+).
  pub rotation : Option[Int]
  /// Mirror left-to-right before applying `rotation`, written into the container without re-encoding; matches
  /// `StreamInfo.mirrored` and `Surface.mirrored`. Only for `Transcoder` with `encoder = "copy"`. `None` keeps
  /// the input's mirroring. Supported containers: MP4, MOV and Matroska (FFmpeg 6.0+).
  pub mirrored : Option[Bool]
}
```

How to encode the pictures. Make one with `video_config`.

### `AudioConfig`

```pion
pub struct AudioConfig {
  /// Rate (Hz) and channels of the samples given to `write_audio` (`ReadOptions` can ask for them). A rate the encoder does not take
  /// is resampled to the next one it does.
  pub sample_rate : Int
  pub channels : Int
  /// What `write_audio` gets. The encoder takes the format of its own that keeps most of it: with `F32`, `flac` writes 24
  /// bits. The usual one of WAV still has 16: name `pcm_s24le` or `pcm_f32le`.
  pub sample_format : SampleFormat
  pub encoder : String
  pub bit_rate : Int64
  pub options : Array[(String, String)]
  /// What the file says of the track: `[("language", "fra"), ("title", "Commentary")]`. Languages have the three
  /// letters of ISO 639-2. Containers keep the names they know.
  pub tags : Array[(String, String)]
}
```

How to encode one track of sound. Make one with `audio_config`.

### `video_config`

```pion
pub fn video_config(width : Int = 0, height : Int = 0, fps : Int = 0) -> VideoConfig
```

For `Transcoder` 0, or nothing, is what the input has; a `Writer` has to be told all three.

### `audio_config`

```pion
pub fn audio_config(sample_rate : Int = 0, channels : Int = 0) -> AudioConfig
```

For `Transcoder` 0, or nothing, is what the input has; a `Writer` has to be told both.

### `Writer`

```pion
pub val struct Writer
```

An output file being written. Copies share one native writer.

### `Metadata`

```pion
pub struct Metadata {
  /// `[("title", "A walk"), ("artist", "Somebody"), ("date", "2026")]`. Those that tell what wrote a file
  /// (`encoder`, `major_brand`) are left out.
  pub tags : Array[(String, String)]
  /// In the order they start, each later than the one before (else `BadArg`). One that ends behind the start of the
  /// next is cut there.
  pub chapters : Array[Chapter]
  /// A JPEG or PNG file (else `BAD_COVER`) of at most 64 MiB, for MP4, M4A, MP3, FLAC and Matroska: `COPY_CONTAINER`
  /// for others, MOV too.
  pub cover : Option[Bytes]
}
```

What a new file says of itself. Make one with `metadata`; `MediaInfo` has the tags and chapters of a file that is there, `cover` its picture. Containers drop the tags and chapters they have no place for.

### `metadata`

```pion
pub fn metadata() -> Metadata
```

Nothing: `Metadata::{ ..metadata(), tags: [("title", "A walk")] }`.

### `Cue`

```pion
pub struct Cue {
  pub start_us : Int64
  pub end_us : Int64
  /// What it says, lines apart by `\n`.
  pub text : String
  /// The same with the codes of ASS where it has any (`{\\i1}Hello{\\i0}`), as `read_subtitles` found it. It counts
  /// only while it says what `text` says: a new `text` needs no change here.
  pub styled : String
}
```

A subtitle text and when it is shown, in microseconds. Make one with `cue`.

### `cue`

```pion
pub fn cue(start_us : Int64, end_us : Int64, text : String) -> Cue
```

### `SubtitlesConfig`

```pion
pub struct SubtitlesConfig {
  /// In any order; each ends after it starts (else `BadArg`). MP4 shows one at a time: where some overlap, the file
  /// gets one with the text of all of them for that time.
  pub cues : Array[Cue]
  /// `subrip`, `ass`, `webvtt` or `mov_text`. Empty: what the container takes, SubRip in Matroska.
  pub encoder : String
  /// `[("language", "ger")]`, as for sound.
  pub tags : Array[(String, String)]
}
```

One track of subtitles. Make one with `subtitles_config`.

### `subtitles_config`

```pion
pub fn subtitles_config(cues : Array[Cue]) -> SubtitlesConfig
```

### `WriterConfig`

```pion
pub struct WriterConfig {
  pub video : Option[VideoConfig]
  /// The tracks of sound, at most 32; `write_audio` takes the number of one, 0 is the first. Players start with
  /// that one.
  pub audio : Array[AudioConfig]
  /// Tracks of subtitles, at most 32. MP4, MOV, Matroska and WebM take them, `.srt`, `.ass` and `.vtt` files one and
  /// nothing else; `COPY_CONTAINER` for others.
  pub subtitles : Array[SubtitlesConfig]
  /// The container (`mp4`, `matroska`). Empty: the file name decides.
  pub format : String
  /// Options of the container: `[("movflags", "frag_keyframe+empty_moov")]` for an MP4 that can be played while it
  /// is being written. For ASF (including WMV and WMA), omit `audio_preload` or set it to `0` (`BadOption` otherwise).
  pub options : Array[(String, String)]
  /// MP4 and MOV (else `COPY_MP4_ONLY`): puts the index at the beginning, so that a player can start before it has
  /// the whole file. `finish` then writes the file a second time.
  pub index_first : Bool
  /// Encoder threads. 0 is automatic.
  pub threads : Int
  /// What the file says of itself.
  pub metadata : Metadata
  /// How streams are marked, as for `Remuxer::create`: `[("a:1", "comment"), ("s", "+forced")]`.
  pub dispositions : Array[(String, String)]
  /// Stream codec tags as FFmpeg's `-tag` / `-vtag` / `-atag` / `-stag`: `[("v", "hvc1")]`, `[("v:0", "XVID")]`, `[("a", "mp4a")]`.
  pub codec_tags : Array[(String, String)]
  /// Files to put in, fonts for its subtitles as a rule. Matroska alone holds them (`ATTACHMENT_REFUSED`).
  pub attachments : Array[Attachment]
}
```

What goes into a file, and how. Make one with `writer_config`.

### `writer_config`

```pion
pub fn writer_config() -> WriterConfig
```

Nothing to write yet: `WriterConfig::{ ..writer_config(), video: Some(..), audio: [..] }`.

### `Writer::create`

```pion
pub fn Writer::create(
  path : String,
  video : Option[VideoConfig],
  audio : Option[AudioConfig],
  format : String = "",
  threads : Int = 0,
) -> Result[Writer, FfmpegError]
```

Creates the file at `path`, replacing one that is there, with one track of sound at most; `open` has more to choose. `format` names the container (`mp4`, `matroska`); empty, the file name decides.

### `Writer::open`

```pion
pub fn Writer::open(path : String, config : WriterConfig) -> Result[Writer, FfmpegError]
```

Creates the file at `path`, replacing one that is there. Nothing is created or replaced when an encoder or an option is refused.

### `Writer::open_url`

```pion
pub fn Writer::open_url(url : String, config : WriterConfig, network : Network = network()) -> Result[Writer, FfmpegError]
```

Sends what it writes to an address, to which FFmpeg connects by itself: RTMP, RTSP, SRT and what else this build speaks. `network` and the errors are as for `Reader::open_url`. Without a `format` RTMP gets FLV, SRT, RIST, UDP and TCP get MPEG-TS, RTSP its own. A server wants pictures no faster than they are shown: the program keeps the time.

`close` does not wait until the other side has everything where the protocol has no end, as with SRT and UDP: what is still under way may be lost.

Each call fails with `NET_TIMEOUT` once one packet took longer than `Network.timeout_ms`, and a writer that failed stays `Finished`; open another one to go on.

The format `tee` writes to several places at once, files among them, each of which has to be allowed by the list: `Writer::open_url("[f=flv]rtmp://...|[f=mpegts]copy.ts", config, network=network(protocols=["rtmp", "tcp", "file"]))`. Its `use_fifo` and `fifo_options` are `BadArg`: FFmpeg would open the outputs where nobody can check them.

### `Writer::open_memory`

```pion
pub fn Writer::open_memory(config : WriterConfig) -> Result[Writer, FfmpegError]
```

Writes into memory instead of a file; `finish_bytes` gives the result, 2 GiB at most. `WriterConfig.format` has to be given (`BadArg` without). `index_first` is refused, and so is `movflags=+faststart` among the options, as are formats that write several files.

### `Writer::measure`

```pion
pub fn Writer::measure(stats : String, video : VideoConfig, threads : Int = 0) -> Result[Writer, FfmpegError]
```

The first of two passes: finds out how hard the pictures are to encode and writes that, and no film, to the file `stats`. Give it all pictures as you would write them, then `finish`. Then write the film with the same `video` and `measured: stats`: the encoder now spends its bits where they are needed, and the file gets the size that `bit_rate` says. For a given quality instead of a given size, one pass with the encoder's `crf` does as well in half the time.

`video` has to name its encoder and a `bit_rate` (`BadArg`). `libx264`, `libx265`, `libvpx`, `libvpx-vp9`, `libaom-av1`, `mpeg4`, `mpeg2video` and `mpeg1video` can do it, `NO_PASSES` for others. `libx264` and `libx265` put a second file beside `stats`, with a longer name: use a folder of your own and remove it afterwards. The encoder trusts what it reads there.

### `Writer::write_video`

```pion
pub fn Writer::write_video(self : Writer, rgba : Bytes) -> Result[Unit, FfmpegError]
```

Encodes the next picture (`width * height * 4` bytes, or `* 8` with `Rgba16`, rows top-down) one frame after the last. With `VideoConfig.variable_rate` and more frames a second than the container can tell apart (100 in a GIF), it comes at the next time that the container has.

### `Writer::write_video_at`

```pion
pub fn Writer::write_video_at(self : Writer, rgba : Bytes, pts_us : Int64) -> Result[Bool, FfmpegError]
```

Encodes a picture shown from `pts_us` on, at the nearest frame of the configured rate. Returns `false`, and drops it, when that frame is already written. With `VideoConfig.variable_rate` it stays at its time, and is dropped when the one before has the same or a later one. MP4 and MOV hold no picture for longer than about nine hours: `BadArg`, and the writer goes on. GIF shows one for at most 655 s, whatever comes after.

### `Writer::write_audio`

```pion
pub fn Writer::write_audio(self : Writer, pcm : Bytes, track : Int = 0) -> Result[Unit, FfmpegError]
```

Encodes interleaved samples of the configured format that follow those before them in the same track (0 is the first of the configuration). With pictures or several tracks, write all in step: the file interleaves them, and holds back what is ahead.

### `Writer::finish`

```pion
pub fn Writer::finish(self : Writer) -> Result[Unit, FfmpegError]
```

Writes what the encoders still hold and completes the file. Then `close`.

### `Writer::finish_bytes`

```pion
pub fn Writer::finish_bytes(self : Writer) -> Result[Bytes, FfmpegError]
```

`finish` for a writer of `open_memory`: gives the whole file. Then `close`.

### `encode_image`

```pion
pub fn encode_image(frame : VideoFrame, format : String, quality : Int = 90) -> Result[Bytes, FfmpegError]
```

A picture as a whole file: `format` is `jpeg`, `png` or `webp`. `quality`, from 1 to 100, is about what other programs call that; PNG loses nothing whatever it is. PNG and WebP keep alpha, JPEG leaves it out. Of an `Rgba16` picture PNG keeps all 16 bits, the others 8. WebP needs an FFmpeg with `libwebp` (`has_encoder("libwebp")`), else `NoCodec`.

### `Writer::close`

```pion
pub fn Writer::close(self : Writer) -> Result[Unit, FfmpegError]
```

Closes the writer; later calls on any copy return `Err(BadHandle)`. Without `finish` before it, the file is left incomplete.

## Filter graphs

### `FilterInput`

```pion
pub val struct FilterInput {
  /// Its name in the description: `in` is `[in]` there.
  pub label : String
  pub kind : StreamKind
  pub width : Int
  pub height : Int
  pub fps_num : Int
  pub fps_den : Int
  pub sample_rate : Int
  pub channels : Int
  pub sample_format : SampleFormat
  pub pixels : Pixels
}
```

One input of a filter graph. Make one with `video_input` or `audio_input`.

### `video_input`

```pion
pub fn video_input(
  width : Int,
  height : Int,
  fps_num : Int,
  fps_den : Int = 1,
  label : String = "in",
  pixels : Pixels = Pixels::Rgba8,
) -> FilterInput
```

Pictures of that size, `fps_num / fps_den` a second.

### `audio_input`

```pion
pub fn audio_input(
  sample_rate : Int,
  channels : Int,
  label : String = "in",
  sample_format : SampleFormat = SampleFormat::I16,
) -> FilterInput
```

### `FilterOutput`

```pion
pub val struct FilterOutput {
  pub kind : StreamKind
  pub width : Int
  pub height : Int
  /// Frames per second as a fraction; 0 / 0 when the graph does not say (after `setpts`, for one).
  /// End the graph with `fps` to have it.
  pub fps_num : Int
  pub fps_den : Int
  pub sample_rate : Int
  pub channels : Int
}
```

What comes out of a filter graph, to configure a `Writer` with. What does not apply is 0.

### `Filtered`

```pion
pub enum Filtered {
  Out(Frame)
  /// The graph gives nothing more before the input of that index gets a frame, or its `end`.
  Needs(Int)
  End
}
```

### `AnyFiltered`

```pion
pub enum AnyFiltered {
  Out(Int, Frame)
  /// The graph gives nothing more before the input of that index gets a frame, or its `end`.
  Needs(Int)
  /// That output has no more frames; it is told once. The others may have.
  OutputEnd(Int)
  /// No output has more.
  End
}
```

What `Filter::receive_any` gives. The first number is that of the output.

### `Missing`

```pion
pub enum Missing {
  /// These have no shape in the font, nor in one that could stand in. A box is in their place, or nothing.
  Characters(String)
  /// There was no such font, and none that could stand in: every line that uses it is missing, as a whole.
  Everything
  /// It cannot be told: `drawtext` was given no `fontfile`, or one that is not a TrueType or OpenType font.
  Unknown
}
```

### `MissingText`

```pion
pub val struct MissingText {
  /// The font that was asked for by name; for `drawtext`, its file.
  pub font : String
  pub what : Missing
}
```

What of the text is not in the pictures.

### `FontUsed`

```pion
pub val struct FontUsed {
  /// The name that the text asks for; `"Arial"` where it names none, as most SRT files.
  pub asked : String
  /// The one it got, by its PostScript name: `"ArialMT"`, or whatever stands in for it, as `"NotoSansCJKsc-Regular"`.
  pub used : String
  /// The file of that one; `""` when it came out of the subtitles or `fontsdir`, and on Windows.
  pub file : String
}
```

A font that `subtitles` or `ass` drew with.

### `Filter`

```pion
pub val struct Filter
```

A running filter graph with any number of inputs and outputs. Copies share one native graph.

### `filter_path`

```pion
pub fn filter_path(path : String) -> String
```

`path` as it has to stand in a filter graph, whatever characters it has: `"lut3d=\{filter_path(path)}"`, with no quotes around it. It is right for the value of any option.

### `Filter::open`

```pion
pub fn Filter::open(
  graph : String,
  inputs : Array[FilterInput],
  files : Array[String] = [],
  threads : Int = 0,
  sample_format : SampleFormat = SampleFormat::I16,
  pixels : Pixels = Pixels::Rgba8,
  check_text : Bool = false,
  outputs : Array[String] = [],
) -> Result[Filter, FfmpegError]
```

Builds the graph that `graph` describes in FFmpeg's language: `scale=640:-2,hflip`, or with labels `[in]scale=640:-2[a];[a][logo]overlay=10:10`. An input whose label is not in it goes to the first open end without one. It must use every input once (`split` makes more of one) and leave one output open. Sound comes out as `sample_format`, pictures as `pixels`, whatever the inputs have.

For several outputs, at most 64, name them all in `outputs`, by their labels in the graph: `[in]split[a][b];[b]scale=640:-2[small]` with `outputs=["a", "small"]`. Their order gives the numbers that `output`, `receive`, `receive_any` and `close_output` go by. The input is decoded and the shared part of the graph run once for all of them.

The graph may read the files in `files`, and no others: `lut3d`, `subtitles`, `ass`, `movie`, `arnndn`, `fontfile` of `drawtext`. Write a path into it with `filter_path`. A relative path, in the list as in the graph, starts at the folder that the program is in now. Only regular files, and folders for `fontsdir`, can be listed (`BadArg`), and nobody you do not trust may be able to change or replace them while the filter is open. Without the list these are refused (`FilterRefused`), and so are always filters that write files or open devices or libraries; the README has them all. That is all it guards against: a graph may still take any time and memory it likes, so put numbers of strangers into one, never their text.

Where there is no font at all for `subtitles` or `ass`, `receive` fails with `Other(NO_FONT)`. With `check_text` it gives the pictures without that text, and `missing_text` tells which characters of `subtitles`, `ass` and `drawtext` are not in them. Either way a graph with `subtitles` or `ass` puts this package's log callback back whenever it draws, in place of one that the program has set. FFmpeg reads it without a lock: set none of your own while other threads use this package.

### `Filter::output`

```pion
pub fn Filter::output(self : Filter, index : Int = 0) -> Result[FilterOutput, FfmpegError]
```

What comes out of the output of that number, known before the first frame goes in.

### `Filter::send`

```pion
pub fn Filter::send(self : Filter, frame : Frame, input : Int = 0) -> Result[Bool, FfmpegError]
```

Gives a frame of the configured size and `pixels`, or rate, channels and sample format, to an input. `false` when the graph takes nothing more from it (a `trim` has its end): the frame is dropped, and so are later ones. Send what `receive` asks for; what is sent ahead of that waits in memory.

### `Filter::end`

```pion
pub fn Filter::end(self : Filter, input : Int = 0) -> Result[Unit, FfmpegError]
```

Tells the graph that an input has no more frames. `receive` still gives what is in it.

### `Filter::receive`

```pion
pub fn Filter::receive(self : Filter, output : Int = 0) -> Result[Filtered, FfmpegError]
```

The next frame that comes out, or which input has to get one first. Of several outputs it is the first unless `output` says another, and `End` is the end of that one alone.

What comes out of the others meanwhile waits in memory, up to 256 MiB for all of them. Then this fails with `Other(OUTPUT_FULL)` and nothing is lost: take from the others, or `close_output` them, and go on. `receive_any` never comes to that.

### `Filter::receive_any`

```pion
pub fn Filter::receive_any(self : Filter) -> Result[AnyFiltered, FfmpegError]
```

The next frame that comes out of any output, and of which; or which input has to get one first. A frame that came out comes before a wish for more, so what the outputs give does not pile up.

### `Filter::close_output`

```pion
pub fn Filter::close_output(self : Filter, output : Int) -> Result[Unit, FfmpegError]
```

Says that nobody takes from this output any more: the frames that wait in it are freed, and later ones dropped. An input that only led to it is over (`send` answers `false`). This saves memory, not work: FFmpeg goes on making the frames where the inputs lead to other outputs too.

### `Filter::notes`

```pion
pub fn Filter::notes(self : Filter) -> Result[Array[(String, String)], FfmpegError]
```

What the filters measured, as `(name, value)`: they write it on the frames that pass, and this is what stands on the one that `receive` or `receive_any` gave last, whichever output it came from. `ebur128=metadata=1` writes `lavfi.r128.I` on each, the loudness up to there; `silencedetect`, `blackdetect` and `scdet` write only where something begins, ends or changes.

### `Filter::note`

```pion
pub fn Filter::note(self : Filter, name : String) -> Result[Option[String], FfmpegError]
```

The value of the note `name`; `None` when the last frame has none of that name.

### `Filter::missing_text`

```pion
pub fn Filter::missing_text(self : Filter) -> Result[Array[MissingText], FfmpegError]
```

What `subtitles`, `ass` and `drawtext` had to write so far and could not, a line for each font; nothing when all of it is in the pictures. FFmpeg draws on without a word, so ask once the last picture came out, before the film is given to anyone: `open` needs `check_text=true` for it (else `BadArg`). `subtitles` and `ass` tell of the lines that were on so far, `drawtext` of its whole text, but not of what `%{...}` in it stands for, nor `%Y` and the like with `expansion=strftime`. `Unknown` without a font: another thread has set a log callback of its own while a picture was made. Characters that show nothing (joiners, direction marks) are left out, and more than 4096 are not kept.

### `Filter::fonts`

```pion
pub fn Filter::fonts(self : Filter) -> Result[Array[FontUsed], FfmpegError]
```

Which fonts `subtitles` and `ass` drew with so far, a line for each font that a name got: another one stands in where that name is not installed, and for characters that it lacks. At most 256. It needs no `check_text`.

### `Filter::close`

```pion
pub fn Filter::close(self : Filter) -> Result[Unit, FfmpegError]
```

Closes the graph; later calls on any copy return `Err(BadHandle)`.

## Copying without encoding, and subtitles as text

### `Source`

```pion
pub enum Source {
  File(String)
  /// Held in memory until the remuxer is closed.
  Data(Bytes)
}
```

### `Clip`

```pion
pub struct Clip {
  pub source : Source
  /// Video starts at a keyframe, as a rule the last one shown by then: `Remuxer::starts` says which. That is said of
  /// the first one; every other video starts at its own first keyframe from there on.
  pub start_us : Int64
  /// `None` is the end of the input. Pictures shown from here on are left out, save the few that one
  /// before it is decoded from.
  pub end_us : Option[Int64]
  /// Play from the very picture shown at `start_us` on, and the sound with it (sound alone: from exactly
  /// there). The pictures between the keyframe before and that one are STILL IN THE FILE, and players are
  /// only told to skip them: anyone can get them back, and a player that ignores the note shows them. Never
  /// use it to remove something private; for that encode the piece again (`Reader`, `Writer`). MP4 and MOV
  /// only, and only the first clip. Every other video does the same, but one of which an edit list hides
  /// pictures behind the keyframe before: that one starts at its next keyframe.
  pub hide_before_start : Bool
  /// What the program says of the input: `raw_video`, `raw_audio` or `input`. `None`: FFmpeg finds out.
  pub input : Option[Input]
  /// Whether `Transcoder` may decode this clip on video hardware (and stay in GPU memory when scaling and encoding on
  /// the same device). Ignored by `Remuxer`, which never decodes. Default: `Hardware::Off`.
  pub hardware : Hardware
  /// Apply codec and container conformance cropping (such as H.264/HEVC crop rectangles) when decoding (`-apply_cropping`).
  /// Set `false` to keep the full uncropped coded frames. Ignored by `Remuxer`, which never decodes. Default: `true`.
  pub apply_cropping : Bool
}
```

A piece of an input, in microseconds from its start. Make one with `clip`.

### `clip`

```pion
pub fn clip(path : String) -> Clip
```

The whole file at `path`.

### `TranscodeHardware`

```pion
pub val struct TranscodeHardware {
  /// At least one video stream was decoded by a chip or a graphics card. `false` where Apple's software did it, as with HEVC on a
  /// Mac that has no chip for it (a virtual machine).
  pub decode : Bool
  /// At least one video stream scaled on hardware (`scale_cuda`, `scale_vaapi`; macOS downloads to CPU memory for scaling).
  pub scale : Bool
  /// At least one video stream was encoded by a chip or a graphics card. `false` where the software of the system did it, whatever
  /// the encoder is called: on a Mac for what the chip does not take, on Windows for `h264_mf` without `hw_encoding`.
  pub encode : Bool
  /// Frames went from hardware decode to hardware encode without copying through main memory.
  pub zero_copy : Bool
}
```

Which stages of a `Transcoder` ran on video hardware.

### `Track`

```pion
pub struct Track {
  pub source : Source
  /// `StreamInfo.index`. `None` is the best sound, else the first subtitles.
  pub stream : Option[Int]
  /// Where its beginning lies in the new file. Below 0, that much of it is left out.
  pub offset_us : Int64
  /// Its tags in the new file (`[("language", "ger"), ("title", "Commentary")]`). Empty: those it has.
  pub tags : Array[(String, String)]
  /// As in `Clip`.
  pub input : Option[Input]
}
```

Sound or subtitles of another file, beside all the clips. Make one with `track`.

### `track`

```pion
pub fn track(path : String) -> Track
```

The best sound of the file at `path`, from the beginning on.

### `Streams`

```pion
pub enum Streams {
  /// All video and audio; subtitles and covers where the container takes them.
  All
  /// No sound and no subtitles.
  Video
  /// Every audio stream, no video.
  Audio
  /// These of the first input (`StreamInfo.index`); one that the container cannot hold is an error.
  Only(Array[Int])
}
```

Which streams to copy.

### `CopyProgress`

```pion
pub val struct CopyProgress {
  /// The file is complete and at its path.
  pub done : Bool
  pub copied_us : Int64
  /// An estimate until `done`.
  pub total_us : Int64
  pub bytes_written : Int64
  /// An input broke off, and what it lacks is missing in the new file too: of a copy with `keep_cut`, of a `Transcoder` that
  /// was stopped after `INPUT_CUT`. Known for certain once `done`.
  pub cut : Bool
}
```

How far a copy is.

### `Remuxer`

```pion
pub struct Remuxer
```

A new file made of packets copied from others, without decoding them. Copies share one native remuxer.

### `Remuxer::create`

```pion
pub fn Remuxer::create(
  path : String,
  clips : Array[Clip],
  streams : Streams = Streams::All,
  format : String = "",
  index_first : Bool = false,
  metadata : Option[Metadata] = None,
  tracks : Array[Track] = [],
  bsf : Array[(String, String)] = [],
  dispositions : Array[(String, String)] = [],
  codec_tags : Array[(String, String)] = [],
  attachments : Array[Attachment] = [],
  options : Array[(String, String)] = [],
  keep_cut : Bool = false,
  rotation : Option[Int] = None,
  mirrored : Option[Bool] = None,
) -> Result[Remuxer, FfmpegError]
```

Prepares the file at `path` from `clips`, one after another: one clip changes the container or trims, several join. `format` names the container (`mp4`, `matroska`, `mpegts`); empty, the file name decides. Clips that cannot be joined are refused here, with a `JOIN_*` code.

`index_first` puts the index of an MP4 or MOV at its beginning, so that a web page can play it while it loads. The file is written a second time for that, in the last `step`.

The new file takes over tags, chapters and covers from its clips, of the tags and covers those of the first. With `metadata` it has those given there and none of the clips' (`Some(metadata())`: nothing, so no `location` either). What a stream says of itself, such as its language, goes along either way.

`tracks` go in beside the streams of the clips, behind them in the new file: other music (`streams=Streams::Video` leaves out the clips' own sound), another language, subtitles. They run through all clips, end with the last one and never make the file longer. One of which nothing lies in the file is `COPY_EMPTY`. Nothing is encoded, so the container has to take them as they are (`COPY_CONTAINER`).

`bsf` names bitstream filters as FFmpeg's `-bsf` does, for each which streams of the new file and their filters: `[("v", "h264_metadata=colour_primaries=9,filter_units=remove_types=6")]`. Streams are `""` (all), `v`, `a`, `s`, one of a kind (`a:1`) or a number (`2`), covers never; the last one that fits a stream counts, and one that fits none is `BSF_STREAM`. The README lists the filters.

`dispositions` marks streams of the new file as FFmpeg's `-disposition` does: `[("a", "0"), ("s:0", "default+forced")]`. Streams are named as for `bsf`. `+x` adds to what the stream has from its input, `-x` takes away, `0` is none. Without a rule a stream keeps those that the container has a place for; one asked for that it does not keep is `DISPOSITION_FORMAT`.

The files inside Matroska clips and tracks go along into a Matroska file with `Streams::All`, the same one (name and bytes) once; `attachments` go in behind them, which other containers refuse (`ATTACHMENT_REFUSED`). A timecode of the first clip is moved on to where the new file begins.

`options` are the container's, as in `WriterConfig`: `[("movflags", "+frag_keyframe")]`.

An input that breaks off before its end makes `step`, or `create` where nothing of it can be copied, fail with `INPUT_CUT`, and nothing is written. With `keep_cut` it is copied up to its last whole packet instead, the file is finished as ever, and `CopyProgress.cut` says so.

The data goes to a temporary file beside `path`, which takes its place only once complete: until then, and after a failure or an early `close`, whatever was at `path` is untouched.

### `Remuxer::starts`

```pion
pub fn Remuxer::starts(self : Remuxer) -> Array[Int64]
```

Where each clip really starts, from the start of its input: at a keyframe, never later than asked unless the input has none before. With `hide_before_start`, where it is shown from. Below 0 for one that begins with pictures its file hides. Empty for a copy of an address.

### `Remuxer::streams`

```pion
pub fn Remuxer::streams(self : Remuxer) -> Result[Array[Int], FfmpegError]
```

The streams of the first input that are copied, in the order the output has them.

### `Remuxer::step`

```pion
pub fn Remuxer::step(self : Remuxer, budget_ms : Int = 50) -> Result[CopyProgress, FfmpegError]
```

Copies for about `budget_ms` and says how far it is; the last step also finishes the file, and with `index_first` writes it again, however long that takes. Call it until `done`, then `close`. To cancel, `close` instead, from any thread.

### `Remuxer::close`

```pion
pub fn Remuxer::close(self : Remuxer) -> Result[Unit, FfmpegError]
```

Closes the remuxer; later calls on any copy return `Err(BadHandle)`. Before `done` this cancels: the temporary file is removed.

### `remux`

```pion
pub fn remux(
  path : String,
  clips : Array[Clip],
  streams : Streams = Streams::All,
  format : String = "",
  index_first : Bool = false,
  metadata : Option[Metadata] = None,
  tracks : Array[Track] = [],
  bsf : Array[(String, String)] = [],
  dispositions : Array[(String, String)] = [],
  codec_tags : Array[(String, String)] = [],
  attachments : Array[Attachment] = [],
  options : Array[(String, String)] = [],
  rotation : Option[Int] = None,
  mirrored : Option[Bool] = None,
) -> Result[Array[Int64], FfmpegError]
```

`Remuxer` from beginning to end. Returns where each clip really starts.

### `read_subtitles`

```pion
pub fn read_subtitles(
  source : Source,
  stream : Option[Int] = None,
  fix_duration : Bool = false,
) -> Result[Array[Cue], FfmpegError]
```

The text of subtitles: `stream` is a `StreamInfo.index`; `None` is the default one, or the first that is text. Reads the file to its end. Cues that say nothing (drawings) are left out; one of which the file does not say the end lasts until the next, the last for 5 seconds. Text that is not UTF-8 is `InvalidData`, subtitles that are pictures are `NO_TEXT`.

Fonts, colours and places that an ASS file keeps in its styles are not in the cues: copy the stream (`remux`) to keep them. Reads the text cues of subtitle `stream` (`None` = default or first text subtitle stream). Set `fix_duration: true` (`-fix_sub_duration`) to clamp each cue's end time to the next strictly later cue's start time when open-ended or overlapping.

### `write_subtitles`

```pion
pub fn write_subtitles(path : String, cues : Array[Cue]) -> Result[Unit, FfmpegError]
```

Writes `cues` into a file of their own: `.srt`, `.vtt`, `.ass`, or an `.mp4` that `remux` can put beside the picture of another MP4 (`Track`).

### `keyframes`

```pion
pub fn keyframes(
  source : Source,
  from_us : Int64 = 0L,
  to_us : Option[Int64] = None,
) -> Result[Array[Int64], FfmpegError]
```

When the keyframes of the best video stream shown in [`from_us`, `to_us`) are shown. Reads that part of the input: for a long file ask for the part that is looked at. A range that ends before it begins, or is empty, is `BadArg`.

### `keyframe_before`

```pion
pub fn keyframe_before(source : Source, pos_us : Int64) -> Result[Option[Int64], FfmpegError]
```

The keyframe needed to decode the picture at `pos_us`, or the first picture if none is shown yet. An MP4 or MOV edit can hide that keyframe, so it may be absent from `keyframes`. Where a copy starts, `Remuxer::starts` says. Returns `None` when the video has no keyframe.

## Saying what an input is

### `Input`

```pion
pub val struct Input {
  /// FFmpeg's name of the format (`-f`). Empty: it is found by the data.
  pub format : String
  pub options : ImmArray[(String, String)]
  /// Decoders by FFmpeg's name (`-c` before `-i`), each as `(stream, decoder)` where `stream` is `"v"`, `"a"`,
  /// `"s"`, `"v:0"`, `"1"` or `""` for all streams — the same specifiers as `dispositions` and `codec_tags`.
  /// Unknown decoder names fail with `NoCodec` upfront (even on stream copy); unmatched specifiers fail with
  /// `NoStream`; a decoder of another media type fails with `BadArg`. A decoder of the same media type overrides
  /// the container's codec id, and `ReadOptions.hardware` still applies (`Hardware::Auto` offers hardware decoding
  /// when the chosen decoder supports it).
  pub decoders : ImmArray[(String, String)]
}
```

What FFmpeg's command takes before `-i`. Make one with `input`, `raw_video` or `raw_audio`, and give it to `ReadOptions`, `Clip` or `Track`.

### `input`

```pion
pub fn input(
  format : String = "",
  options : ImmArray[(String, String)] = [],
  decoders : ImmArray[(String, String)] = [],
) -> Input
```

A format by FFmpeg's name, options of its demuxer by theirs, and optional per-stream decoders (`-c` before `-i`). An option that the format turns out not to have is an error; so is one that names a file, connects, or takes a check away. The README says which.

### `raw_video`

```pion
pub fn raw_video(pixel_format : String, width : Int, height : Int, fps_num : Int, fps_den : Int = 1) -> Input
```

Pictures without any header, one behind the other. `pixel_format` is FFmpeg's name: "yuv420p", "nv12", "rgba", "yuv420p10le", ... `fps_num / fps_den` are pictures a second.

### `raw_audio`

```pion
pub fn raw_audio(format : String, sample_rate : Int, channels : Int, layout : String = "") -> Input
```

Samples without any header, the channels in turn. `format` is FFmpeg's name: "s16le", "s24le", "s32le", "f32le", "u8", "mulaw", "alaw", ... `layout` says where the speakers of more than two channels are ("5.1", "7.1").

## Changing packets while copying

### `has_bsf`

```pion
pub fn has_bsf(name : String) -> Bool
```

Whether `remux` can use the bitstream filter of that name: this FFmpeg build has it, and it is one of those allowed.

## Changing a filter while it runs

### `Filter::command`

```pion
pub fn Filter::command(self : Filter, filter : String, option : String, value : String) -> Result[Unit, FfmpegError]
```

Gives an option of a filter another value while the graph runs: louder, brighter, another text, another place. It holds for all that the filter does from now on, which begins with the next frame sent once `receive` said `Needs`.

`filter` is its name (`"volume"`), or where the graph has several of them the one it was given there (`"music"` for `volume@music=0.5`, or `"volume@music"`). `option` and `value` are what the graph would say, but `value` is not escaped: `f.command("drawtext", "text", "3:05")`. With the option `"enable"`, `"0"` turns a filter off and `"1"` on again, where FFmpeg lets it have that option at all.

The README lists what can be changed. Anything else is `FilterRefused`: FFmpeg would take more, but some of it ends the process or goes past its memory. `BadFilterOption` is an option that the filter does not have, `Other(COMMAND_TARGET)` a filter that is not there or not the only one, `Other(COMMAND_VALUE)` a value that cannot be. After an error the filter goes on with the value it had.

## Subtitles that are pictures

### `BitmapSubtitle`

```pion
pub struct BitmapSubtitle {
  /// In microseconds, by the clock of the pictures of the same file.
  pub start_us : Int64
  /// `None`: the file does not say, and nothing comes after it.
  pub end_us : Option[Int64]
  /// The size of the picture that the places below belong to. It may be another one than the video has.
  pub width : Int
  pub height : Int
  pub rects : Array[SubtitleRect]
}
```

What is on the screen from `start_us` until `end_us`: one or more pictures at once.

### `SubtitleRect`

```pion
pub struct SubtitleRect {
  /// Its left upper corner. A damaged or careless file may place it partly outside.
  pub x : Int
  pub y : Int
  pub width : Int
  pub height : Int
  /// To be shown also to those who turned subtitles off: a sign, or a language that the film itself translates.
  pub forced : Bool
  /// Red, green, blue and alpha, rows from the top, exactly `width * 4` bytes each. The colours are not multiplied
  /// with alpha.
  pub rgba : Bytes
}
```

One picture of a subtitle.

### `SubtitleReader`

```pion
pub val struct SubtitleReader
```

Reads subtitles that are pictures, one at a time: only one or two are ever in memory. Copies share one native reader.

### `SubtitleReader::open`

```pion
pub fn SubtitleReader::open(
  source : Source,
  stream : Option[Int] = None,
  transfer : Transfer = Transfer::Sdr,
  canvas : Option[(Int, Int)] = None,
) -> Result[SubtitleReader, FfmpegError]
```

Opens the subtitles of a film or of a file of their own (`.sup`, `.idx` beside its `.sub`). `stream` is a `StreamInfo.index`; `None` is the default one of those that are pictures, or else the first. `NO_BITMAPS` when they are text, `NoStream` when there are none.

`transfer` is what the pictures are to be drawn on. For a film with HDR give its `StreamInfo.transfer`: their white becomes as bright as white is there, 203 cd/m2, and their colours those of BT.2020; else they would glare.

`canvas` sets an explicit `(width, height)` for the subtitle canvas (`-canvas_size`), avoiding `NO_CANVAS` when neither the subtitle stream nor a sibling video stream specifies dimensions.

### `SubtitleReader::open_feed`

```pion
pub fn SubtitleReader::open_feed(
  feed : Feed,
  stream : Option[Int] = None,
  transfer : Transfer = Transfer::Sdr,
  canvas : Option[(Int, Int)] = None,
) -> Result[SubtitleReader, FfmpegError]
```

`open` on an input that the program fetches itself; see `Reader::open_feed`.

### `SubtitleReader::next`

```pion
pub fn SubtitleReader::next(self : SubtitleReader) -> Result[Option[BitmapSubtitle], FfmpegError]
```

The next subtitle, or `None` when there are no more. It reads on until it knows when this one is over, which most files say only with the next one. A damaged one is `InvalidData`, and the next call goes on behind it.

### `SubtitleReader::seek`

```pion
pub fn SubtitleReader::seek(self : SubtitleReader, pos_us : Int64) -> Result[Unit, FfmpegError]
```

Moves to `pos_us`: the next subtitle is the one that is on then, with the time it really began, or else the first one after it. To find it this reads from 10 seconds before, and from further back, twice as far each time, while nothing there says what is on.

### `SubtitleReader::close`

```pion
pub fn SubtitleReader::close(self : SubtitleReader) -> Result[Unit, FfmpegError]
```

Closes the reader; later calls on any copy return `Err(BadHandle)`.

### `Filter::send_subtitle`

```pion
pub fn Filter::send_subtitle(self : Filter, sub : BitmapSubtitle, input : Int = 0) -> Result[Bool, FfmpegError]
```

Gives a subtitle to an input of the graph, whose size has to be `sub.width` and `sub.height` (`video_input`). The graph gets a picture that is transparent but for the subtitle, and at its end one without anything, so that FFmpeg's `overlay` shows it exactly as long as it is on; with `eof_action=pass` the film also ends when it should. Send the next one whenever `receive` says that the graph needs this input, and `end` when there are no more. `false` as with `send`.

## Closed captions

### `Captions`

```pion
pub struct Captions {
  /// At least one.
  pub cues : Array[Cue]
  /// Which channel they are of: 1 to 4 for CC1 to CC4.
  pub channel : Int
  /// Some of it could not be read and was left out, or the file breaks off before its end, as far as FFmpeg can tell.
  pub damaged : Bool
}
```

What `read_captions` gives.

### `read_captions`

```pion
pub fn read_captions(
  source : Source,
  stream : Option[Int] = None,
  channel : Option[Int] = None,
) -> Result[Captions, FfmpegError]
```

The closed captions (CEA-608) inside the pictures of H.264, HEVC, MPEG-2 and what else FFmpeg finds them in, or in a track of their own, as QuickTime has it. The cues are like those of `read_subtitles`, by the clock of the pictures.

Look at `damaged` first: with it there may be captions missing.

`channel` is 1 to 4 as in CC1 to CC4; `None` is the one that says something first. `stream` is a `StreamInfo.index`; `None` is a track of captions, or else the best video. It cannot be cancelled.

`cues` is never empty: it is `NO_CAPTIONS` or `CAPTIONS_708` instead. Damaged places are left out, and only where nothing else is there is it `InvalidData`.

Pictures of H.264 and HEVC are not decoded for this, but for raw streams and AVI, which do not say when a picture is shown. The file is read to its end.

## Output while it is made

### `Outlet`

```pion
pub val struct Outlet
```

Where a writer puts what it makes, piece by piece, for the program to take and send as it likes: to a page that plays it meanwhile, over a connection of its own. One thread writes (`Writer::open_outlet`) and another one takes:

```
loop {
  match outlet.next()? {
    Taken::Piece(p) => send(p.data)
    Taken::Nothing => ()
    Taken::End => break
  }
}
```

A call of the writer that finds `max_bytes` or more in it waits first, until less is there, and fails with `OUTLET_FULL` once nobody took anything for `timeout_ms`: whoever takes is gone or far too slow. So the most that ever waits is that and what one call makes. A program that must not wait, as with a live picture, asks `waiting` first and leaves pictures out. One thread can do both: after each call of the writer it takes all there is (`next(timeout_ms=Some(0L))`), and never waits for itself, whatever `max_bytes` is.

In a task of `aio` write in `io.blocking`: a writer waits in C, and in the task itself it would hold up the others of its thread, the one that takes among them. Copies share one native outlet.

### `PieceKind`

```pion
pub enum PieceKind {
  /// Everybody needs it first, whenever they come: one piece or several, all at the beginning. MPEG-TS has none.
  Header
  /// Who comes late can go on from here, behind the header: a keyframe comes first, in MPEG-TS the tables before it.
  Start
  /// What follows on the piece before.
  More
}
```

### `OutletPiece`

```pion
pub struct OutletPiece {
  data : Bytes
  kind : PieceKind
}
```

All pieces, one behind the other, are the file.

### `Taken`

```pion
pub enum Taken {
  Piece(OutletPiece)
  /// None came within the time given.
  Nothing
  /// The writer finished, and everything was taken.
  End
}
```

### `OutletWaiting`

```pion
pub val struct OutletWaiting {
  pieces : Int64
  bytes : Int64
}
```

What the writer made and nobody took yet.

### `Outlet::new`

```pion
pub fn Outlet::new(max_bytes : Int64 = 16777216L, timeout_ms : Int = 30000) -> Result[Outlet, FfmpegError]
```

`BadArg` unless both are above 0.

### `Outlet::next`

```pion
pub fn Outlet::next(self : Outlet, timeout_ms : Option[Int64] = None) -> Result[Taken, FfmpegError]
```

The next piece, for which it waits at most `timeout_ms` (`None` = no limit; 0 or less = not at all). What was made before a failure comes before the failure: `OUTLET_BROKEN` when the writer failed or was closed before `finish`, `OUTLET_FULL` when it gave up waiting. A call that waits when `close` comes ends with `OUTLET_CLOSED`, later ones are `BadHandle`.

### `Outlet::waiting`

```pion
pub fn Outlet::waiting(self : Outlet) -> Result[OutletWaiting, FfmpegError]
```

### `Outlet::close`

```pion
pub fn Outlet::close(self : Outlet) -> Result[Unit, FfmpegError]
```

Ends every wait on it, on any thread, and forgets what nobody took. A writer that has more after this fails with `OUTLET_CLOSED`, and so does a `Remuxer::step` that waits for a server.

### `Writer::open_outlet`

```pion
pub fn Writer::open_outlet(outlet : Outlet, config : WriterConfig) -> Result[Writer, FfmpegError]
```

`open` into an outlet, which takes one writer ever. `WriterConfig.format` has to be "mpegts", "flv", "mp4", "mov", "matroska" or "webm" (`BadArg` otherwise). MP4 and MOV come in fragments, as pages play them: a new one begins at each keyframe, or each second where there are no pictures, so a piece comes only as often as that; `movflags`, `frag_duration` and `frag_size` among the options cut elsewhere. Refused is what goes back in the file: `index_first`, `global_sidx`, `hybrid_fragmented`, `add_keyframe_index`, `cues_to_front`, `reserve_index_space`.

`finish` tells that everything is in the outlet, not that it was taken. `close` before `finish` ends the outlet with `OUTLET_BROKEN`, so that nobody takes half a film for a whole one.

## Marks, attachments and timecode

### `Attachment`

```pion
pub struct Attachment {
  pub name : String
  /// Empty: told by the name of a font.
  pub mime : String
  pub data : Bytes
}
```

A file to put into another one. Make one with `attachment`.

### `attachment`

```pion
pub fn attachment(name : String, data : Bytes, mime : String = "") -> Attachment
```

A font for subtitles, as a rule. `mime` may be left out where `name` ends with `.ttf`, `.ttc`, `.otf` or `.otc`.

### `AttachmentInfo`

```pion
pub val struct AttachmentInfo {
  /// `StreamInfo.index`: for `read_attachment` and `Streams::Only`.
  pub index : Int
  /// As the file says it, which may be anything: `../../x`, the name of a device, that of another attachment. Never
  /// write to a path made of it.
  pub name : String
  pub mime : String
  pub bytes : Int64
}
```

A file inside a Matroska file.

### `Reader::attachments`

```pion
pub fn Reader::attachments(self : Reader) -> Result[Array[AttachmentInfo], FfmpegError]
```

The files inside the input, in their order.

### `Reader::read_attachment`

```pion
pub fn Reader::read_attachment(self : Reader, index : Int, max_bytes : Int64 = 67108864L) -> Result[Bytes, FfmpegError]
```

The bytes of the attachment with that `index`; `NoStream` when there is none, `ATTACHMENT_LIMIT` when it is larger than `max_bytes`.

### `attachments`

```pion
pub fn attachments(source : Source) -> Result[Array[AttachmentInfo], FfmpegError]
```

`Reader::attachments` of a file or bytes.

### `read_attachment`

```pion
pub fn read_attachment(source : Source, index : Int, max_bytes : Int64 = 67108864L) -> Result[Bytes, FfmpegError]
```

`Reader::read_attachment` of a file or bytes.

## Streaming packet and frame inspection

### `PacketInfo`

```pion
pub struct PacketInfo {
  pub stream : Int
  pub kind : StreamKind
  /// Presentation time (us from the input's start); `None` when the container gives none.
  pub pts_us : Option[Int64]
  /// Decoding time (us from the input's start); `None` when the container gives none.
  pub dts_us : Option[Int64]
  /// Duration in microseconds; `None` when 0 or unknown.
  pub duration_us : Option[Int64]
  /// Packet size in bytes.
  pub size : Int64
  /// Byte offset in the input; `None` when unknown.
  pub pos : Option[Int64]
  pub keyframe : Bool
  /// Packet marked `AV_PKT_FLAG_DISCARD` (`D` flag in `ffprobe`).
  pub discard : Bool
  /// Packet marked `AV_PKT_FLAG_CORRUPT` (`C` flag in `ffprobe`).
  pub corrupt : Bool
  /// Owned copy of the raw compressed packet bytes when opened with `data: true`; empty otherwise.
  pub data : Bytes
  /// Packet side data as `(FFmpeg side-data name, raw bytes)` when opened with `data: true`; empty otherwise.
  pub side_data : ImmArray[(String, Bytes)]
}
```

One demuxed packet, as `ffprobe -show_packets` reports it.

### `PictureType`

```pion
pub enum PictureType {
  /// Not a video frame, or unknown.
  None
  I
  P
  B
  S
  SI
  SP
  BI
}
```

Picture coding type of a video frame (`ffprobe` `pict_type`).

### `FrameInfo`

```pion
pub struct FrameInfo {
  pub stream : Int
  pub kind : StreamKind
  /// Presentation time (us from the input's start); `None` when unknown.
  pub pts_us : Option[Int64]
  /// Best-effort timestamp (us from the input's start); `None` when unknown.
  pub best_effort_pts_us : Option[Int64]
  /// Duration in microseconds; `None` when 0 or unknown.
  pub duration_us : Option[Int64]
  pub keyframe : Bool
  pub pict_type : PictureType
  /// Coded picture size (0 for non-video).
  pub width : Int
  pub height : Int
  /// Pixel format for video (`yuv420p`, `yuv420p10le`), sample format for audio (`fltp`).
  pub format : String
  /// Video sample aspect ratio (0 when unknown).
  pub sar_num : Int
  pub sar_den : Int
  /// Video colour tags (empty when unspecified).
  pub color_primaries : String
  pub color_transfer : String
  pub color_space : String
  pub color_range : String
  pub interlaced : Bool
  pub top_field_first : Bool
  /// Per-frame HDR light metadata (`ContentLightLevel` / `MasteringDisplayMetadata`), when present.
  pub light : Option[Light]
  /// Audio fields (0 for non-video / non-audio).
  pub sample_rate : Int
  pub channels : Int
  pub samples : Int
  pub corrupt : Bool
  /// Frame side data as `(FFmpeg side-data name, raw bytes)` when opened with `side_data: true`; empty otherwise.
  pub side_data : ImmArray[(String, Bytes)]
}
```

Metadata of one decoded frame (without RGBA / PCM conversion), as `ffprobe -show_frames` reports it.

### `PacketReader`

```pion
pub val struct PacketReader
```

Reads packets one by one without decoding, keeping memory constant for files of any length. Copies share one native reader.

### `FrameReader`

```pion
pub val struct FrameReader
```

Decodes frames one by one to inspect their metadata without RGBA / PCM conversion, keeping memory constant for files of any length. Copies share one native reader.

### `PacketReader::open`

```pion
pub fn PacketReader::open(
  source : Source,
  stream : Option[Int] = None,
  start_us : Option[Int64] = None,
  end_us : Option[Int64] = None,
  data : Bool = false,
  input : Option[Input] = None,
) -> Result[PacketReader, FfmpegError]
```

Opens `source` to inspect demuxed packets one by one. `stream` limits output to one `StreamInfo.index` (`None` = all streams). When `start_us` is given, reading starts from the nearest keyframe at or before `start_us` so packets can be fed straight to a decoder. When `end_us` is given, each stream finishes once its own DTS reaches `end_us` (so B-frames whose PTS precedes `end_us` and wide-interleaved tracks are not missed; sparse tracks stop once another stream is 10 s past `end_us`). Set `data: true` to copy each packet's raw compressed bytes and packet side data into `PacketInfo`. `input` optionally specifies the demuxer format, demuxer options, or per-stream decoders (`Input`).

### `PacketReader::info`

```pion
pub fn PacketReader::info(self : PacketReader) -> Result[MediaInfo, FfmpegError]
```

### `PacketReader::clock_us`

```pion
pub fn PacketReader::clock_us(self : PacketReader) -> Result[Int64, FfmpegError]
```

The time, by the input's own clock, that this reader calls 0 (same as `Reader::clock_us`).

### `PacketReader::codec_data`

```pion
pub fn PacketReader::codec_data(self : PacketReader, stream : Int) -> Result[Bytes, FfmpegError]
```

Codec extradata (for example `avcC`, `hvcC`, or AAC `AudioSpecificConfig`) for `stream`; empty when the codec has none.

### `PacketReader::packets_read`

```pion
pub fn PacketReader::packets_read(self : PacketReader) -> Result[Int64, FfmpegError]
```

How many packets have been demuxed so far, those of streams that nobody asked for too. After `next` returns an error on a damaged or truncated file, this tells at which packet reading failed.

### `PacketReader::next`

```pion
pub fn PacketReader::next(self : PacketReader) -> Result[Option[PacketInfo], FfmpegError]
```

### `PacketReader::close`

```pion
pub fn PacketReader::close(self : PacketReader) -> Result[Unit, FfmpegError]
```

### `FrameReader::open`

```pion
pub fn FrameReader::open(
  source : Source,
  stream : Option[Int] = None,
  start_us : Option[Int64] = None,
  end_us : Option[Int64] = None,
  threads : Int = 0,
  side_data : Bool = false,
  input : Option[Input] = None,
) -> Result[FrameReader, FfmpegError]
```

Opens `source` to inspect decoded frame metadata one by one. `stream` limits decoding to one `StreamInfo.index` (`None` = all video and audio streams). When `start_us` is given, decoding begins at the nearest keyframe at or before `start_us`, and only frames at or after `start_us` are returned. `threads`: decoder threads (`0` = automatic). Set `side_data: true` to copy each frame's raw FFmpeg side data into `FrameInfo.side_data`. `input` optionally specifies the demuxer format, demuxer options, or per-stream decoders (`ffprobe -c` / `-codec`).

### `FrameReader::info`

```pion
pub fn FrameReader::info(self : FrameReader) -> Result[MediaInfo, FfmpegError]
```

### `FrameReader::clock_us`

```pion
pub fn FrameReader::clock_us(self : FrameReader) -> Result[Int64, FfmpegError]
```

The time, by the input's own clock, that this reader calls 0 (same as `Reader::clock_us`).

### `FrameReader::packets_read`

```pion
pub fn FrameReader::packets_read(self : FrameReader) -> Result[Int64, FfmpegError]
```

Approximately how many packets have been demuxed so far. With multi-threaded decoding (`threads != 1`), the decoder may buffer several packets ahead of the frame that failed.

### `FrameReader::frames_read`

```pion
pub fn FrameReader::frames_read(self : FrameReader) -> Result[Int64, FfmpegError]
```

How many frames have been returned so far.

### `FrameReader::next`

```pion
pub fn FrameReader::next(self : FrameReader) -> Result[Option[FrameInfo], FfmpegError]
```

### `FrameReader::close`

```pion
pub fn FrameReader::close(self : FrameReader) -> Result[Unit, FfmpegError]
```

## From films to films

### `Output`

```pion
pub struct Output {
  pub to : CopyTo
  /// As for a `Writer`, but nothing has to be said: `writer_config()` alone gives what `ffmpeg -i in out` does. A size,
  /// rate or number of channels of 0 is that of the input, and with only one of width and height the picture keeps its
  /// shape. The depth of colour, HDR, uneven times and the layout of the channels stay as they are wherever the encoder
  /// takes them. One `AudioConfig` stands for all tracks that have none of their own. A setting for a stream that the output
  /// has not is `NoStream`.
  ///
  /// The encoder `"copy"` hands a stream on as it is, without loss and with next to no work, while others are encoded:
  /// `audio_config()` with it is `-c:a copy`. Nothing else can be set for that stream, and no filter or graph can reach it
  /// (`BadArg`); `COPY_CONTAINER` when the format has no place for its codec.
  ///
  /// What tells a `Writer` about the program's pictures and samples is `BadArg` here, since the input says it: `pixels`,
  /// `transfer`, `light` and `sample_format`.
  pub config : WriterConfig
  /// Which streams it gets, in this order: `"[name]"` of the graph, or `"0:v"` (all video of the first input), `"0:a:1"`
  /// (its second sound), `"1:2"` (`StreamInfo.index` 2 of the second input). With `?` behind it, it need not be there. Empty:
  /// all that the graph gives if this is the only output, and of each kind that it does not give the best stream of all
  /// inputs, where the container has that kind.
  pub map : Array[String]
  /// A filter for the pictures of the inputs that `map` names, such as `"scale=-2:720"`, and one for their sound, such as
  /// `"loudnorm"`: one way in, one way out. What comes from the graph is filtered there: `BadArg` for an output that
  /// gets some of that kind from it.
  pub filter : String
  pub audio_filter : String
  /// `true`: tags and chapters of the first input, where `config.metadata` has none of the same name (`("comment", "")`
  /// takes one away). `false`: only those of `config.metadata`, so no `location` of a phone either.
  pub keep_metadata : Bool
}
```

One of the files that a `Transcoder` makes. Make one with `output`.

### `output`

```pion
pub fn output(
  path : String,
  map : Array[String] = [],
  filter : String = "",
  audio_filter : String = "",
  config : WriterConfig = writer_config(),
) -> Output
```

The file at `path`.

### `Transcoder`

```pion
pub val struct Transcoder
```

New films made from others. Copies share one native transcoder. It works on two threads of its own beside those of the decoders and encoders, and only a little ahead: when nobody calls `step`, everything stands still.

### `Transcoder::open`

```pion
pub fn Transcoder::open(
  inputs : Array[Clip],
  outputs : Array[Output],
  graph : String = "",
  files : Array[String] = [],
  threads : Int = 0,
) -> Result[Transcoder, FfmpegError]
```

Prepares `outputs` from `inputs`; `step` does the work. This is the `ffmpeg` command: each clip is an `-i`, `graph` its `-filter_complex`, and with the same settings the streams come out the same.

The graph names what it takes `[0:v]`, `[1:a:0]` and so on, and what it gives as it likes: each of its outputs has to go into exactly one file, by its name in `Output.map`. Clips are joined by its `concat`: `"[0:v][0:a][1:v][1:a]concat=n=2:v=1:a=1"`. The rules for filters and `files` are those of `Filter::open`.

A clip starts and ends at the very picture and sample here, whatever its keyframes. Only where its pictures are copied it starts at the keyframe before, with all its streams. `Clip.hide_before_start` then has players begin at the moment asked for, in MP4 and MOV; it is `BadArg` when no stream is copied. Pictures are turned upright, those that are copied only by what the file says; pixels that are not square stay so, and the file says it. A stream that changes its size on the way is scaled to what it began with.

Without a `bit_rate` or an option for the quality the encoder's own default counts. Where that is one fixed small number (`mpeg4`, `libopenh264`, the encoders of systems and graphics cards), the pictures get a rate that goes with their size and number instead.

Everything that can be refused is refused here, before any file is made. Each output goes to a temporary file beside its path; once all are complete they take their places, so an output may replace an input. Two outputs with one path are `BadArg`, and so are formats of many files (`hls`, `dash`).

Subtitles go along as `ffmpeg` has them do: with a `map` those it names, without one the first that the container can hold, converted if need be; not then for an output with subtitles of its own, from a `concat` or into an outlet. So do the cover and, with ASS subtitles, the attachments, unless `keep_metadata` is `false`.

`threads` is for the graph and for each decoder; `WriterConfig.threads` for the encoders and `Output.filter`.

### `Transcoder::open_url`

```pion
pub fn Transcoder::open_url(
  url : String,
  outputs : Array[Output],
  network : Network = network(),
  graph : String = "",
  files : Array[String] = [],
  threads : Int = 0,
  input : Option[Input] = None,
  hardware : Hardware = Hardware::Off,
) -> Result[Transcoder, FfmpegError]
```

`open` on what an address gives, a camera for instance: smaller into a file, on into a page (`Output.to`), or both. What is said there of `outputs`, `graph`, `files` and `threads` holds here too; the one input is `[0:v]`, `[0:a]`. `network`, `input`, the errors and whom to trust are as for `Reader::open_url`.

The address is asked once and read as it comes, forward only, so a piece in the middle cannot be asked for. A stream that is under way starts with the first keyframe that comes, at time 0; pictures before it are left out.

`step` does not wait for the other side longer than its `budget_ms`. When the connection breaks, or nothing came for `Network.timeout_ms`, the steps go on until all that came is encoded, and then each one fails with the reason. Nothing is lost by that: `stop`, and the steps after it finish the outputs. `close` instead removes them. `InvalidData` is a damaged piece here too, behind which it goes on; a connection that brings nonsense is an error of its own.

### `Transcoder::measure`

```pion
pub fn Transcoder::measure(
  inputs : Array[Clip],
  stats : String,
  video : VideoConfig,
  map : String = "",
  filter : String = "",
  graph : String = "",
  files : Array[String] = [],
  threads : Int = 0,
) -> Result[Transcoder, FfmpegError]
```

The first of two passes, as `Writer::measure`: finds out how hard the pictures are to encode and writes that to the file `stats`. Then encode the same inputs with the same `video`, but `measured: stats`. `map` names the one stream of pictures if it is not the best one. Like a film, the statistics take the place of `stats` only once they are whole.

### `Transcoder::step`

```pion
pub fn Transcoder::step(self : Transcoder, budget_ms : Int = 50) -> Result[CopyProgress, FfmpegError]
```

Works for about `budget_ms` and says how far it is: `copied_us` of the first output, `bytes_written` of all. The last step finishes the files, with `index_first` longer than its budget. Call it until `done`, then `close`. A full disk ends all outputs, and leaves no file. `InvalidData` says that a piece of an input is damaged: `close`, or go on calling it for a film without that piece, which is what the `ffmpeg` command makes. Damage that FFmpeg's decoders hide is no error. Several damaged pieces close together may be told as one.

`INPUT_CUT` says that an input breaks off, once all that is whole in it and in the others is encoded; `message()` says which. `close` leaves nothing. `stop` keeps it: the steps after it finish the outputs, and `cut` is then `true`. The same two ways are open when the connection of `open_url` broke.

`COPY_EMPTY` when nothing came for one of the outputs, for instance since its filter took all away: then no output is kept. `NO_FONT` when a filter has subtitles to draw and there is no font at all. While an outlet is full it waits, as `Remuxer::step`.

### `Transcoder::stop`

```pion
pub fn Transcoder::stop(self : Transcoder) -> Result[Unit, FfmpegError]
```

Ends the outputs with what is encoded by now, from any thread: the next step finishes them. `COPY_EMPTY` from it when one has no picture or sound yet. Of `open_url` it ends the reading, and the steps encode what had come by then; with a filter that has no end, as `apad`, they do not.

### `Transcoder::missing_text`

```pion
pub fn Transcoder::missing_text(self : Transcoder) -> Result[Array[MissingText], FfmpegError]
```

What the filters had to write so far and is not in the pictures, as `Filter::missing_text` tells it: characters that no font has. That is no error, so ask once `step` was `done`, before `close`. From any thread.

### `Transcoder::fonts`

```pion
pub fn Transcoder::fonts(self : Transcoder) -> Result[Array[FontUsed], FfmpegError]
```

Which fonts the subtitles are drawn with so far, as `Filter::fonts`. From any thread, before `close`.

### `Transcoder::hardware`

```pion
pub fn Transcoder::hardware(self : Transcoder) -> Result[TranscodeHardware, FfmpegError]
```

Reports which stages (decode, scale, encode, zero-copy) used video hardware so far. Call before `close`.

### `Transcoder::close`

```pion
pub fn Transcoder::close(self : Transcoder) -> Result[Unit, FfmpegError]
```

Closes the transcoder; later calls on any copy return `Err(BadHandle)`. Before `done` this cancels, from any thread, and removes the temporary files.

### `Transcoder::run`

```pion
pub fn Transcoder::run(self : Transcoder) -> Result[Unit, FfmpegError]
```

All that is left: steps until `done`, then closes it, also after an error, damage and `INPUT_CUT` too. For whoever needs no progress; `close` on another thread cancels it.

### `transcode`

```pion
pub fn transcode(
  from : String,
  to : String,
  filter : String = "",
  audio_filter : String = "",
  video : Option[VideoConfig] = None,
  audio : Option[AudioConfig] = None,
  map : Array[String] = [],
  start_us : Int64 = 0L,
  end_us : Option[Int64] = None,
  files : Array[String] = [],
  hardware : Hardware = Hardware::Off,
) -> Result[Unit, FfmpegError]
```

Makes the film `to` from the film `from`: `transcode("in.mov", "out.mp4")` is `ffmpeg -i in.mov out.mp4`. The parameters are those of `Clip`, `Output` and `WriterConfig`; for more than one input or output, progress and a way to cancel take a `Transcoder`, whose description holds here too. After an error, `INPUT_CUT` too, there is no file.

`NO_FONT` here also when no font has a letter of the subtitles, which any character of a script is, a Chinese one too. It comes when that is to be drawn, and `message()` says which. An emoji or another sign that no font has is no error, nor is what a `drawtext` lacks. A `Transcoder` makes the film either way and tells what is missing (`missing_text`).

### `measure`

```pion
pub fn measure(
  from : String,
  stats : String,
  video : VideoConfig,
  filter : String = "",
  start_us : Int64 = 0L,
  end_us : Option[Int64] = None,
  files : Array[String] = [],
  hardware : Hardware = Hardware::Off,
) -> Result[Unit, FfmpegError]
```

`Transcoder::measure` from beginning to end, for one film: before `transcode` with the same parameters and `VideoConfig.measured`. A letter that no font has is an error here as well.

## Pictures that stay in the video hardware's memory

### `Decoded`

```pion
pub enum Decoded {
  /// A picture that stayed where the video hardware put it. The program closes it.
  Surface(Surface)
  /// Sound, or a picture as `Reader::read_frame` gives it.
  Frame(Frame)
}
```

What `Reader::read_decoded` gives.

### `Step`

```pion
pub enum Step {
  /// What `Reader::read_decoded` gives.
  Here(Decoded)
  /// A picture before the place that `Reader::seek` was asked for: its `pts_us` and `duration_us`. It was only decoded, because
  /// those behind it need it, and neither copied nor converted. `Reader::read_passed` gives it.
  Passed(Int64, Int64)
}
```

What `Reader::read_step` gives.

### `Surface`

```pion
pub val struct Surface {
  /// Presentation time and duration, from the start of the input.
  pub pts_us : Int64
  pub duration_us : Int64
  /// Its size as it lies there.
  pub width : Int
  pub height : Int
  /// How to show it: mirrored left to right if `mirrored`, then turned clockwise by `rotation` degrees (0, 90, 180 or 270), with
  /// the size `shown_width` x `shown_height`, where pixels are square. Phones record lying down. The reader leaves that to
  /// the program, with `ReadOptions.upright` too, since a layer or a shader turns pictures at next to no cost.
  pub rotation : Int
  pub mirrored : Bool
  pub shown_width : Int
  pub shown_height : Int
  // and private fields
}
```

A picture in the memory of the video hardware. **Always `close` it**: it is not freed by itself, and one of 3840 x 2160 that is forgotten keeps 25 MB (12 MB with 8 bits a colour) until the program ends. `Reader::surfaces_held` counts them.

It is the caller's alone: its reader may read on, `seek` or be closed, and the picture stays as it is. Any thread may use or close it. Copies share one native picture.

### `PixelBuffer`

```pion
pub struct PixelBuffer
```

What `Surface::with_pixel_buffer` lends.

### `PixelBuffer::ptr`

```pion
pub fn PixelBuffer::ptr(self : PixelBuffer) -> Ptr
```

The picture as a `CVPixelBufferRef` of CoreVideo, for a native function. Null once `with_pixel_buffer` has returned.

### `Reader::read_decoded`

```pion
pub fn Reader::read_decoded(self : Reader) -> Result[Option[Decoded], FfmpegError]
```

`read_frame`, but with `ReadOptions.surfaces` above 0 a picture stays in the memory of the video hardware when it can, neither copied nor converted: for a program that hands it to the system's own layer or to the graphics card.

So far VideoToolbox does that (macOS, iOS). As a `Frame`, in RGBA, come the pictures of all other systems, those that FFmpeg decodes itself and those of films cut off at the left or the top. That can change in the middle of a film, so be ready for either. `upright` and `hdr` are only about RGBA: a surface comes as the film has it and says how it is to be shown.

With `surfaces` of them held it is `Other(SURFACES_HELD)`, and never RGBA in place of one: close one and call again, and nothing is lost. The sound behind that picture waits too, so let `surfaces` be one or two more than the program shows and keeps ready.

### `Reader::read_step`

```pion
pub fn Reader::read_step(self : Reader) -> Result[Option[Step], FfmpegError]
```

`read_decoded`, but it comes back on the way to a place, too. Behind a `seek` every picture from the keyframe on has to be decoded, which can take more than a second in 4K, and `read_frame` and `read_decoded` come back only with the one that is shown there. This also says `Passed` for each picture before it, so a program that is to be somewhere else by then can `seek` at once: a player whose user drags a pointer along the film. And it can show one of them meanwhile (`read_passed`).

### `Reader::read_passed`

```pion
pub fn Reader::read_passed(self : Reader) -> Result[Option[Decoded], FfmpegError]
```

The picture of the last `Step::Passed`, as `read_decoded` gives one. It is there until the next picture is given or `seek` is called, and `None` then. Behind a `seek` past the end of the film, once `read_step` has said `None`, it is the last one that the film has.

### `Reader::surfaces_held`

```pion
pub fn Reader::surfaces_held(self : Reader) -> Result[Int, FfmpegError]
```

How many pictures of this reader are held: 0 once each `Surface` is closed.

### `Surface::with_pixel_buffer`

```pion
pub fn Surface::with_pixel_buffer[T](self : Surface, use_it : (PixelBuffer) -> T) -> Result[T, FfmpegError]
```

Calls `use_it` with the system's own object of this picture (`PixelBuffer::ptr`): for a native function that shows it or makes a texture of it. It is valid until `use_it` returns, whoever closes the surface meanwhile. Native code that needs it for longer retains it (`CVPixelBufferRetain`, as `CALayer.contents` does), and the picture stays as it is until that is released. Never write into it, since the decoder may need it for the pictures behind.

Its colours are said on it as the film has them (`kCVImageBufferTransferFunctionKey` and the like), HDR with the light of `StreamInfo.light`, also where only the container says so. How it lies is not: `Surface.rotation` and the fields behind it.

### `Surface::rgba`

```pion
pub fn Surface::rgba(self : Surface) -> Result[VideoFrame, FfmpegError]
```

This very picture as `read_frame` would have given it, so upright if that was asked for: for a still while the film is paused, or where it cannot be shown as it is. The surface stays open.

### `Surface::close`

```pion
pub fn Surface::close(self : Surface) -> Result[Unit, FfmpegError]
```

Gives the memory back. Later calls on any copy return `Err(BadHandle)`. It waits for nobody, so it may be called inside `with_pixel_buffer` too.

## Reading sound ahead of pictures

### `NextSound`

```pion
pub enum NextSound {
  Block(Int, AudioFrame)
  /// The film has no sound here: silence in its place, as long as `duration_us` says.
  Silence(Int, AudioFrame)
  /// Waiting for more input.
  Later
  /// The packets of pictures fill the space. Read some pictures before asking again.
  Full
  /// The film has no more sound. Pictures may still wait.
  Over
}
```

What `Reader::read_sound` gives. The number is that of the stream (`StreamInfo.index`).

### `Reader::read_sound`

```pion
pub fn Reader::read_sound(self : Reader, max_bytes : Int64, wait : Bool) -> Result[NextSound, FfmpegError]
```

The next sound, past all pictures that come before it in the file. For players: some sound has to lie ready, or it breaks off, while decoded pictures are large and only a few of them can. With `read_frame` alone a program has to take every picture on the way to the next sound, and an input that comes only once, like a `Feed`, has no second reader to ask.

Pictures passed over wait as compressed packets. Reading stops when these reach `max_bytes`, counting an extra 1024 bytes per packet. The last packet can take the total over the limit. Calls that give pictures (`read_frame`, `read_decoded`, `read_step`) take the waiting packets first. A seek drops them except with `Parts`, which can only go forward.

`wait` says how much this sound is needed.

With `false` it takes what is here. It gives `Later` when a `Feed` or `Parts` needs more input. It still waits for data that only the demuxer knows it needs, such as the rest of a packet larger than any before. With `true` it waits for input as `read_frame` does.

At `max_bytes` it gives `Full`. Only reading pictures can make room. With `true`, except on a `Feed`, the reader first gives silence up to the time of the pictures read.

After 10 s of pictures without sound the reader gives `Silence`. With `wait` it does so after 2 s, except on a `Feed`: there it allows the same 10 s however fast the pieces come. Silence goes by the time of the pictures. Sound that comes too late is left out. If the input breaks off, a reader with video reports the cut after the last picture, a reader of sound alone after the last sound.

An input may be several recordings, one behind the other, each with a clock of its own. Where one has no sound, `Silence` for all of it comes before the sound of the next. So a player hears each sound with its own pictures. For this the reader looks at what follows the sound, up to 1 s of it. A program that asked for sound here gets this silence from `read_frame` as well, there in step with the pictures and as an `AudioFrame` of zeros.

`BadArg` for `max_bytes` below 1 and for a reader of devices, `NoStream` for one without sound.

### `Reader::recording`

```pion
pub fn Reader::recording(self : Reader) -> Result[Int64, FfmpegError]
```

Which recording the last frame is of, in an input that is several recordings one behind the other: 0 for the first, and one more each time the clock of the pictures goes back by more than 1 s, or on by more than 10 minutes. Each has the same times again, so a player tells by this which pictures and which sound belong together. Ask behind each call that gives a picture, sound or silence.

A recording without pictures has the number of the one before it. Behind a seek the one that has the time asked for is 0; `Parts` count on, since they only go forward. Always 0 without pictures and for devices.

## cut

### `Remuxed`

```pion
pub struct Remuxed {
  /// Where each clip really starts, as `remux` says it.
  pub starts : Array[Int64]
  /// An input broke off (`INPUT_CUT`): what it lacks is missing in the new file too.
  pub cut : Bool
}
```

What `remux_keep_cut` made.

### `remux_keep_cut`

```pion
pub fn remux_keep_cut(
  path : String,
  clips : Array[Clip],
  streams : Streams = Streams::All,
  format : String = "",
  index_first : Bool = false,
  metadata : Option[Metadata] = None,
  tracks : Array[Track] = [],
  bsf : Array[(String, String)] = [],
  dispositions : Array[(String, String)] = [],
  codec_tags : Array[(String, String)] = [],
  attachments : Array[Attachment] = [],
  options : Array[(String, String)] = [],
  rotation : Option[Int] = None,
  mirrored : Option[Bool] = None,
) -> Result[Remuxed, FfmpegError]
```

`remux` for files that may break off, to save what can be read of them: each input is copied up to its last whole packet and the new file is finished as ever. `cut` says whether something is missing. Fails with `COPY_EMPTY` when there is nothing to save.

An MP4 or MOV has its index at the end as a rule. One that lost it cannot be opened, and nothing of it can be saved here.

## keyframes

### `Keyframes`

```pion
pub enum Keyframes {
  /// The encoder chooses (default).
  Auto
  /// At `0`, `interval_us`, `2 * interval_us`, … (for example `Every(2_000_000L)` for every 2 s). For HLS and DASH,
  /// FFmpeg cuts segments only at keyframes: if `Every` and `hls_time` / `seg_duration` do not divide evenly, each
  /// segment waits for the next keyframe at or after the segment duration.
  Every(Int64)
  /// At each given timestamp in microseconds (duplicates and unsorted order are accepted; timestamps past the end of
  /// the film are ignored; empty, negative, or > 65,536 entries are `BadArg`).
  At(Array[Int64])
  /// At the input's own keyframes (`Transcoder` only; `BadArg` on `Writer`). If frame-rate conversion drops an input
  /// keyframe, the next kept picture becomes a keyframe.
  Source
}
```

Where the video encoder must place keyframes (in addition to any it chooses). All times are in microseconds on the output timeline; the first picture whose time is at or after each target becomes a true IDR keyframe.

## list

### `demuxers`

```pion
pub fn demuxers() -> Array[String]
```

Container formats that this FFmpeg build and package can read (`-demuxers`), sorted by name. Excludes capture devices and formats blocked by the bridge (such as `avisynth` and `vapoursynth`).

### `muxers`

```pion
pub fn muxers() -> Array[String]
```

Container formats that this FFmpeg build and package can write (`-muxers`), sorted by name. Excludes output devices and formats blocked by the bridge (such as `fifo`).

### `filters`

```pion
pub fn filters() -> Array[String]
```

Filter names allowed by this package and present in the linked FFmpeg build (`-filters`), sorted by name. Includes file-reading filters (`ass`, `subtitles`, `lut3d`, `movie`, ...) that require `files`.

### `pixel_formats`

```pion
pub fn pixel_formats() -> Array[String]
```

Pixel format names known to this FFmpeg build (`-pix_fmts`, `-show_pixel_formats`), sorted by name.

### `sample_formats`

```pion
pub fn sample_formats() -> Array[String]
```

Audio sample format names known to this FFmpeg build (`-sample_fmts`), sorted by name.

### `channel_layouts`

```pion
pub fn channel_layouts() -> Array[String]
```

Standard channel layout names known to this FFmpeg build (`-layouts`), sorted by name.

### `hwaccels`

```pion
pub fn hwaccels() -> Array[String]
```

Hardware acceleration kinds known to this FFmpeg build (`-hwaccels`), sorted by name. Of the FFmpeg that comes along `cuda` is one only where this machine has a card of NVIDIA.

### `dispositions`

```pion
pub fn dispositions() -> Array[String]
```

Stream disposition names known to this FFmpeg build (`-dispositions`), sorted by name.

### `colors`

```pion
pub fn colors() -> Array[String]
```

Named colours known to this FFmpeg build (`-colors`), sorted by name.

## live

### `CopyTo`

```pion
pub enum CopyTo {
  /// To the file at this path, which it takes the place of only once complete.
  File(String)
  /// Piece by piece to whoever takes from it.
  Outlet(Outlet)
}
```

Where a copy goes.

### `Remuxer::create_outlet`

```pion
pub fn Remuxer::create_outlet(
  outlet : Outlet,
  clips : Array[Clip],
  format : String,
  streams : Streams = Streams::All,
  metadata : Option[Metadata] = None,
  tracks : Array[Track] = [],
  bsf : Array[(String, String)] = [],
  dispositions : Array[(String, String)] = [],
  codec_tags : Array[(String, String)] = [],
  attachments : Array[Attachment] = [],
  options : Array[(String, String)] = [],
  keep_cut : Bool = false,
  rotation : Option[Int] = None,
  mirrored : Option[Bool] = None,
) -> Result[Remuxer, FfmpegError]
```

`create` into an outlet: a film in another container, sent on while it is copied. `format` is one of those of `Writer::open_outlet`, and what is said there of formats, of options that go back in the file, of waiting and of the end holds here too: `step` waits while the outlet is full, and `close` before `done` ends it with `OUTLET_BROKEN`. `Clip.hide_before_start` is refused, and a clip of a joined film begins at its keyframe as in a file.

### `Remuxer::open_url`

```pion
pub fn Remuxer::open_url(
  url : String,
  to : CopyTo,
  network : Network = network(),
  streams : Streams = Streams::All,
  format : String = "",
  index_first : Bool = false,
  metadata : Option[Metadata] = None,
  bsf : Array[(String, String)] = [],
  dispositions : Array[(String, String)] = [],
  codec_tags : Array[(String, String)] = [],
  attachments : Array[Attachment] = [],
  options : Array[(String, String)] = [],
  input : Option[Input] = None,
  rotation : Option[Int] = None,
  mirrored : Option[Bool] = None,
) -> Result[Remuxer, FfmpegError]
```

Copies what an address gives, without decoding it: a camera into a file, or on into a page. `network` and the errors are as for `Reader::open_url`, and so are `input` and whom to trust. `format`, `streams` and the rest are as in `create`; only an outlet has to have a `format`.

The address is asked once and read as it comes. A copy of a stream that is under way starts with the first keyframe that comes, at time 0; pictures before it are left out. A timecode stays as the server says it, since the output begins before that keyframe is known. Each `step` waits for the other side for up to `Network.timeout_ms`. When a step fails because the connection broke or nothing came, what was copied is not lost: `stop`, and the steps after it finish the output. `close` instead removes it. The same holds for a film that is itself broken off on the server (`INPUT_CUT`).

### `Remuxer::stop`

```pion
pub fn Remuxer::stop(self : Remuxer) -> Result[Unit, FfmpegError]
```

Ends the output with what is copied by now, from any thread: the steps after this one finish it, the last with `done`. A step that waits for the other side stops waiting. `COPY_EMPTY` from the step when no picture was copied yet (of sound alone: nothing). The way to end a copy of a camera, which has no end of its own.
