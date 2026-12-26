# ffmpeg_stream: every public type and function

<!-- Written from src/ by `pionc run packages/aio/e2e/docs -- write`. Do not edit it here. -->

How they work together, with examples: [README.md](README.md), [中文说明](README.zh.md).

## What there is

- **[The stream, and serving it](#the-stream-and-serving-it)**
  - Types: [`StreamError`](#streamerror), [`StreamOptions`](#streamoptions), [`Ask`](#ask), [`Taken`](#taken), [`Failure`](#failure), [`StreamInfo`](#streaminfo), [`Stream`](#stream)
  - Functions: [`stream_options`](#stream_options)
  - `StreamError`: [`message`](#streamerrormessage)
  - `Stream`: [`open`](#streamopen), [`next`](#streamnext), [`give`](#streamgive), [`room`](#streamroom), [`wanted`](#streamwanted), [`moved`](#streammoved), [`done`](#streamdone), [`fail`](#streamfail), [`refuse`](#streamrefuse), [`info`](#streaminfo-1), [`seek`](#streamseek), [`pick_quality`](#streampick_quality), [`pick_sound`](#streampick_sound), [`skipped`](#streamskipped), [`close`](#streamclose)

- **[Reading pictures and sound](#reading-pictures-and-sound)**
  - Types: [`StreamReader`](#streamreader)
  - `Stream`: [`reader`](#streamreader-1)
  - `StreamReader`: [`info`](#streamreaderinfo), [`read_frame`](#streamreaderread_frame), [`quality`](#streamreaderquality), [`set_video_skip_before`](#streamreaderset_video_skip_before), [`take_skipped_video`](#streamreadertake_skipped_video), [`set_video_discard`](#streamreaderset_video_discard), [`close`](#streamreaderclose)

- **[Qualities and sounds](#qualities-and-sounds)**
  - Types: [`Quality`](#quality), [`Sound`](#sound)

- **[What is asked for, and what was left out](#what-is-asked-for-and-what-was-left-out)**
  - Types: [`AskKind`](#askkind), [`Skipped`](#skipped)

## The stream, and serving it

### `StreamError`

```pion
pub enum StreamError {
  BadArg
  /// `Stream::close` was called.
  Closed
  /// Nothing that was needed came for `timeout_ms`.
  TimedOut
  /// The program refused such an address (`Stream::refuse`).
  Refused(AskKind)
  /// The program could not get it (`Stream::fail`), or the answer had another length than the playlist says.
  Failed(AskKind)
  /// More than the limit of `StreamOptions`, or than a playlist, a key or an initialization may have.
  TooLarge(AskKind)
  BadPlaylist(String)
  Unsupported(String)
  /// The key does not fit.
  Decrypt
  /// What FFmpeg says about a segment.
  Media(ffmpeg::FfmpegError)
}
```

Why the stream cannot go on. It stays so: every later `read_frame` says it again.

### `StreamError::message`

```pion
pub fn StreamError::message(self : StreamError) -> String
```

### `StreamOptions`

```pion
pub val struct StreamOptions {
  /// Segments that are asked for ahead of the reader, 1..=16, of pictures and of sound that comes apart from them.
  pub ahead : Int
  /// Asks that are out at the same time, 1..=8.
  pub max_asks : Int
  /// The most bytes of one segment, at most 256 MiB. Another one is an error, `TooLarge`.
  pub max_segment_bytes : Int64
  /// The most bytes that were given and wait to be played, at most 1 GiB. Beyond it `give` answers `Wait`, except to
  /// the segment that the reader needs next: there may be one more of those, two with sound of its own.
  pub max_waiting_bytes : Int64
  /// How long the reader waits while nothing at all comes. In a live stream at least three times the length of a segment.
  pub timeout_ms : Int
  /// What the connection carries, bits per second: the stream begins with the best quality that needs no more. 0 begins
  /// with the first of the playlist.
  pub bandwidth : Int64
  /// Sizes, formats and what to leave out, as for a file. With `width` and `height` 0 pictures have the size of the
  /// quality they come from, so it changes with `pick_quality`; each `VideoFrame` says its own. Sound keeps the rate and
  /// the channels it began with. `video_stream` and `audio_streams` have to be left empty.
  pub read : ffmpeg::ReadOptions
}
```

### `stream_options`

```pion
pub fn stream_options() -> StreamOptions
```

### `Ask`

```pion
pub val struct Ask {
  /// Never used again for another.
  pub id : Int64
  pub kind : AskKind
  /// Absolute, of any scheme.
  pub url : String
  /// The part that is wanted: its offset and its length. None is all of it.
  pub range : Option[(Int64, Int64)]
  /// How often it failed before (`Failure::Retry`).
  pub tries : Int
}
```

Something the program is to fetch, or to refuse. The address comes from the playlist, so from somebody else: look at it, and at every address a server redirects to, BEFORE connecting there.

### `Taken`

```pion
pub enum Taken {
  More
  /// They were taken, but enough is waiting: call `room` before more is read from the connection.
  Wait
  /// Nobody wants them any more, after a seek or another choice. Leave the rest of the answer.
  Unwanted
}
```

What became of the bytes given.

### `Failure`

```pion
pub enum Failure {
  /// Ask for it again after so many milliseconds, under another `id`. There is no limit: look at `Ask.tries`. The reader
  /// goes on waiting only for `timeout_ms` all the same, so that has to be longer than an outage that is to be sat out.
  Retry(Int64)
  /// Leave this segment out. What follows keeps its time, and `skipped` tells of the hole. For anything but a segment
  /// this is `Stop`.
  Skip
  /// The reader gives what comes before it and then fails with `Failed`.
  Stop
}
```

What to do about something that could not be fetched.

### `StreamInfo`

```pion
pub val struct StreamInfo {
  /// More will follow. Once the server says that it was the last, this is `false`.
  pub is_live : Bool
  /// The first time that can be had: 0 for a recording. In a live stream it grows, since servers keep the last part alone;
  /// times count from the first segment of the first playlist that came.
  pub from_us : Int64
  /// Up to where there is something now.
  pub duration_us : Int64
  /// In the order of the playlist, which need not be by size. The index is what `pick_quality` takes.
  pub qualities : ImmArray[Quality]
  /// Of all qualities. Empty when there is no choice.
  pub sounds : ImmArray[Sound]
  /// The quality that is loaded. What the reader shows may still be the one before: `StreamReader::quality`.
  pub quality : Int
}
```

### `Stream`

```pion
pub val struct Stream
```

A stream. Copies are the same stream, and any thread may use them.

### `Stream::open`

```pion
pub fn Stream::open(url : String, options : StreamOptions) -> Result[Stream, StreamError]
```

`url` is that of a playlist, of qualities or of segments, or of a DASH manifest. Nothing is fetched until `next` is called.

### `Stream::next`

```pion
pub fn Stream::next(self : Stream) -> Option[Ask]
```

Waits until something is to be fetched. Several threads may ask, each for one thing at a time; `None` once the stream is closed or has failed. The order is that in which the reader needs things.

### `Stream::give`

```pion
pub fn Stream::give(self : Stream, id : Int64, bytes : Bytes) -> Taken
```

The next bytes of `id`, in order. Bytes for something that is not wanted any more, or was answered already, do nothing.

### `Stream::room`

```pion
pub fn Stream::room(self : Stream, id : Int64) -> Bool
```

Waits after `Taken::Wait` until there is room for more. `false` when it is not wanted any more: leave the rest of the answer. That also happens when the reader needs something else first; this is then asked for again later.

### `Stream::wanted`

```pion
pub fn Stream::wanted(self : Stream, id : Int64) -> Bool
```

Whether `id` is still of use. Does not wait: for a download that takes long to begin.

### `Stream::moved`

```pion
pub fn Stream::moved(self : Stream, id : Int64, url : String) -> Unit
```

The program followed a redirect to `url`, after it had looked at that address. What a playlist names without a server is then looked for there. To be called before `done`.

### `Stream::done`

```pion
pub fn Stream::done(self : Stream, id : Int64) -> Unit
```

All bytes of `id` were given.

### `Stream::fail`

```pion
pub fn Stream::fail(self : Stream, id : Int64, what : Failure) -> Unit
```

`id` cannot be fetched, or not all of it. What was given of it is forgotten.

### `Stream::refuse`

```pion
pub fn Stream::refuse(self : Stream, id : Int64) -> Unit
```

The program does not allow this address. As `Failure::Stop`, but the reader fails with `Refused`.

### `Stream::info`

```pion
pub fn Stream::info(self : Stream) -> Option[StreamInfo]
```

What the playlists say, `None` until they came. `StreamReader::info` waits for them.

### `Stream::seek`

```pion
pub fn Stream::seek(self : Stream, at_us : Int64) -> Unit
```

Moves to `at_us` from the start, from any thread. Asks that are of no use for that are over. The next picture is the one shown at that time, and the next sound is the block that holds it. Where segments meet, the playlist decides which one that time is in, and it may be some milliseconds off: then the next picture is the first of the segment. Past the end nothing is left. In a live stream a time that is gone means the first there is, and one that is still to come the place where it would begin to play.

### `Stream::pick_quality`

```pion
pub fn Stream::pick_quality(self : Stream, index : Int) -> Result[Unit, StreamError]
```

Goes over to another quality with the first segment that has not come yet; asks for the old one end then. Pictures go on without a hole and without a repetition. `BadArg` for one that is not there, or before `info` is.

### `Stream::pick_sound`

```pion
pub fn Stream::pick_sound(self : Stream, index : Int) -> Result[Unit, StreamError]
```

Goes over to another sound in the same way. A quality that does not have it plays the one it begins with.

### `Stream::skipped`

```pion
pub fn Stream::skipped(self : Stream) -> ImmArray[Skipped]
```

The holes so far: segments that the program left out with `Failure::Skip`, those the playlist marks as missing, and those of a live stream that the server had no more when their turn came. Neighbours are one hole. At most 10000 are kept. After a seek back they are listed again when they are passed again.

### `Stream::close`

```pion
pub fn Stream::close(self : Stream) -> Unit
```

Ends everything: `next` and `room` answer at once, and the reader fails with `Closed`.

## Reading pictures and sound

### `StreamReader`

```pion
pub struct StreamReader
```

Decodes a stream. Belongs to one thread.

### `Stream::reader`

```pion
pub fn Stream::reader(self : Stream) -> Result[StreamReader, StreamError]
```

The one reader of the stream; `BadArg` for a second one.

### `StreamReader::info`

```pion
pub fn StreamReader::info(self : StreamReader) -> Result[StreamInfo, StreamError]
```

Waits for the playlists.

### `StreamReader::read_frame`

```pion
pub fn StreamReader::read_frame(self : StreamReader) -> Result[Option[ffmpeg::Frame], StreamError]
```

The next picture or block of sound, by their times, which count from the start of the stream; `None` at the end, from where `Stream::seek` still leads back. Waits while its bytes are on their way.

After `Media(InvalidData)` the next call goes on behind the damage. Every other error is for good.

### `StreamReader::quality`

```pion
pub fn StreamReader::quality(self : StreamReader) -> Int
```

The quality of the last picture: an index into `StreamInfo.qualities`.

### `StreamReader::set_video_skip_before`

```pion
pub fn StreamReader::set_video_skip_before(
  self : StreamReader,
  min_pts_us : Option[Int64],
) -> Result[Unit, StreamError]
```

Skips video-frame RGBA conversion and output for frames whose end (`pts_us + duration_us`) is at or before `min_pts_us` in stream time, while still decoding them to keep reference frames intact and still returning all audio frames. Pass `None` to stop skipping. `Stream::seek` clears this.

### `StreamReader::take_skipped_video`

```pion
pub fn StreamReader::take_skipped_video(self : StreamReader) -> Int64
```

Returns and resets the number of video frames skipped by `set_video_skip_before` since the last call.

### `StreamReader::set_video_discard`

```pion
pub fn StreamReader::set_video_discard(
  self : StreamReader,
  mode : ffmpeg::VideoDiscard,
) -> Result[Unit, StreamError]
```

Controls which video frames the decoder itself may skip (`ffmpeg::Reader::set_video_discard`). `Stream::seek` resets this to `VideoDiscard::Default`.

### `StreamReader::close`

```pion
pub fn StreamReader::close(self : StreamReader) -> Unit
```

Frees what the reader holds. The stream needs its own `close`.

## Qualities and sounds

### `Quality`

```pion
pub val struct Quality {
  /// What the connection has to carry at most, bits per second. 0 = the playlist does not say.
  pub bandwidth : Int64
  /// 0 = the playlist does not say.
  pub width : Int
  pub height : Int
  /// Pictures per 1000 seconds, 0 = the playlist does not say.
  pub frames_per_1000_s : Int64
  /// As in the playlist: "avc1.64001f,mp4a.40.2".
  pub codecs : String
  // and private fields
}
```

One way to watch the stream.

### `Sound`

```pion
pub val struct Sound {
  pub name : String
  /// "en", "zh-Hans"; "" = the playlist does not say.
  pub language : String
  /// As in the playlist: "2", "6". "" = it does not say.
  pub channels : String
  /// The one to begin with.
  pub is_default : Bool
  // and private fields
}
```

One of several languages, or of several mixes.

## What is asked for, and what was left out

### `AskKind`

```pion
pub enum AskKind {
  Playlist
  Key
  /// What decoders need before the first segment.
  Init
  Segment
}
```

What an `Ask` is for.

### `Skipped`

```pion
pub val struct Skipped {
  pub at_us : Int64
  pub duration_us : Int64
  /// Whether it is of the sound that comes in segments of its own.
  pub is_sound : Bool
}
```

A part of the stream that is not played.
