# `ffmpeg_player` API Reference

## Core Types

- `Player`: Thread-safe (`Send`) media player handle. Copies share the same underlying player.
- `PlayerOptions` / `player_options()`:
  - `width`, `height`: target RGBA output dimensions (`0` keeps source size).
  - `upright`: auto-rotate phone recordings (`true` by default).
  - `hdr`: `ffmpeg::Hdr` (`ToSdr` by default).
  - `hardware`: `ffmpeg::Hardware` (`Auto` by default).
  - `surfaces`: let pictures stay in the memory of the video hardware where they can (macOS), for `Player::picture_decoded` (`false` by default). `BadArg` together with `width`, `height` or `Hardware::Off`. `upright` and `hdr` say nothing about those pictures, and `Player::open_stream` gives RGBA either way.
  - `sample_rate`, `channels`: audio output format (`48000`, `2` by default).
  - `audio_buffer_ms`: audio ring buffer target in ms (`40` by default).
  - `buffer_low_ms` / `buffer_high_ms`: buffering watermarks (`40` / `150` ms).
  - `max_video_queue_bytes`: budget for queued decoded pictures (`128 MiB` by default, at least two pictures). A change to a larger picture can exceed it. A `Feed` can also hold compressed packets and a stream can exceed the budget for sound. See [Memory](README.md#memory).
  - `audio_out`: optional caller-provided `audio_out::AudioOut` (e.g. `AudioOut::open_fake`).
  - `audio_sink`: optional `FakeAudioOut` for deterministic virtual-clock tests.
- `PlaybackStatus`: `Paused | Playing | Buffering | Ended | Failed`.
- `PlayerState`: snapshot returned by `Player::state()` (`status`, `position_us`, `duration_us`, `buffered_us`, `rate`, `volume`, `audio_track`, `subtitle_track`, `no_audio_device`, `dropped_frames`, `repeated_frames`, `on_surface`, `error`). `on_surface`: whether the picture handed out last was one that had stayed in the memory of the video hardware.
- `PictureResult`: `New(ffmpeg::VideoFrame) | Unchanged | Empty`.
- `Picture`: zero-copy decoded video frame (`pts_us`, `duration_us`, `width`, `height`, `rgba : ImmBytes`).
- `PictureImmResult`: `New(Picture) | Unchanged | Empty`.
- `PictureDecodedResult`: `Surface(ffmpeg::Surface) | Rgba(Picture) | Unchanged | Empty`. A `Surface` is the caller's to `close`.
- `PlayerError`: `BadArg | Closed | NoMedia | Unsupported(String) | Media(ffmpeg::FfmpegError) | Stream(ffmpeg_stream::StreamError) | Audio(String) | Corrupt(Int64, String)`.

## Opening & Closing

- `Player::open(path : String, options : PlayerOptions = player_options()) -> Result[Player, PlayerError]`
- `Player::open_bytes(data : Bytes, options : PlayerOptions = player_options()) -> Result[Player, PlayerError]`
- `Player::open_imm(data : ImmBytes, options : PlayerOptions = player_options()) -> Result[Player, PlayerError]`
- `Player::open_feed(feed : ffmpeg::Feed, options : PlayerOptions = player_options()) -> Result[Player, PlayerError]`
- `Player::open_stream(stream : ffmpeg_stream::Stream, options : PlayerOptions = player_options()) -> Result[Player, PlayerError]`
- `Player::close(self : Player) -> Unit` — non-blocking from any thread; stops audio immediately and exits workers promptly.

## Transport & Tracks (All Non-Blocking)

- `Player::play(self : Player) -> Result[Unit, PlayerError]` — starts or resumes playback; calling `play()` while `Ended` automatically rewinds to 0 and replays.
- `Player::pause(self : Player) -> Result[Unit, PlayerError]`
- `Player::seek(self : Player, pos_us : Int64) -> Result[Unit, PlayerError]` — clamps to `[0, duration_us]`, coalesces rapid seeks, clears `Corrupt` failures. Until the exact picture is there, a file or a film in memory may give others, each nearer to `pos_us` than the one shown. A seek to where the last one is still going changes nothing.
- `Player::set_rate(self : Player, rate : Float) -> Result[Unit, PlayerError]` — `[0.25, 4.0]` via pitch-preserving `atempo`.
- `Player::set_volume(self : Player, volume : Float) -> Result[Unit, PlayerError]` — `[0.0, 2.0]`.
- `Player::select_audio(self : Player, stream_index : Int) -> Result[Unit, PlayerError]` — validates stream index (`BadArg` if nonexistent), seeks new track to current position. Not supported on `Feed` or `Stream` sources (returns `BadArg`).
- `Player::select_subtitles(self : Player, stream_index : Option[Int]) -> Result[Unit, PlayerError]` — validates stream index (`BadArg` if nonexistent), loads cues asynchronously. Not supported on `Feed` or `Stream` sources (returns `BadArg`).

## Polling (All Non-Blocking)

- `Player::picture(self : Player, at_mono_us : Option[Int64] = None) -> PictureResult`
- `Player::picture_imm(self : Player, at_mono_us : Option[Int64] = None) -> PictureImmResult` — zero-copy `ImmBytes` variant avoiding per-frame RGBA copies on the caller's thread.
- `Player::picture_decoded(self : Player, at_mono_us : Option[Int64] = None) -> PictureDecodedResult` — like `picture_imm`, but with `surfaces` a picture that stayed in the memory of the video hardware comes as it is, neither copied nor converted.
- `Player::subtitle(self : Player) -> Option[ffmpeg::Cue]`
- `Player::state(self : Player) -> PlayerState`

## Clock & Testing Helpers

- `AudioClock` / `AudioClock::position_at(self : AudioClock, at_us : Int64) -> Int64`
- `FakeAudioOut` (`new`, `advance_us`, `now_us`, `set_no_device`, `simulate_device_change`, `records`, `flush_count`, `is_closed`, `write_f32_bytes`, `clock`, `flush`, `set_paused`, `set_volume`, `close`)
- `mono_us() -> Int64`, `live_workers() -> Int64`
