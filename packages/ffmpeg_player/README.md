# ffmpeg_player

Local audio and video playback for Pion over `packages/ffmpeg`, `packages/ffmpeg_stream`, and `packages/audio_out`.

Give it a file, in-memory bytes, a streaming `ffmpeg::Feed`, or an HLS/DASH `ffmpeg_stream::Stream`: it manages background decoding, audio output, A/V clock synchronization, rate control (`atempo`), coalesced seeks, subtitles, and track switching without blocking your UI thread.

## Quick start

```pion
import "ffmpeg_player"

fn main(world : World) -> Unit {
  let p = match ffmpeg_player::Player::open("film.mkv", ffmpeg_player::player_options()) {
    Ok(p) => p
    Err(e) => {
      io_println(world, e.message())
      return
    }
  }
  let _ = p.play()
  // In your UI frame loop (non-blocking):
  match p.picture() {
    ffmpeg_player::PictureResult::New(frame) => {
      // Upload `frame.rgba` (frame.width x frame.height) to your GPU texture.
      let _ = frame.pts_us
    }
    ffmpeg_player::PictureResult::Unchanged => ()
    ffmpeg_player::PictureResult::Empty => ()
  }
  let st = p.state()
  let _ = st.position_us
  p.close()
}
```

## Design guarantees

- **Audio is the master clock**: video presentation follows `AudioClock::position_frames` (or `position_at(vsync_mono_us)` for next-vsync prediction). Video-only inputs fall back to the monotonic system clock.
- **No audio starvation on lagged containers**:
  - `Player::open` (file) and `Player::open_bytes` (memory) run separate video and audio readers on separate threads, so a full video queue never blocks audio. The decoded video queue is capped by `max_video_queue_bytes` (default **128 MiB**, minimum 2 frames) to bound 4K memory use.
  - `Player::open_feed` and `Player::open_stream` run a single reader thread plus an audio pump thread, dynamically expanding the video queue (up to `max_video_queue_bytes`) whenever audio runs low.
- **Non-blocking UI calls**: `picture()`, `subtitle()`, `state()`, `play()`, `pause()`, `seek()`, `set_rate()`, `set_volume()`, `select_audio()`, `select_subtitles()`, and `close()` never block on decoding or I/O.
- **Coalesced seeks & keyframe-first preview**: rapid `seek()` calls coalesce so only the latest target is decoded; when a file's nearest keyframe is >2 s before the target, the keyframe is shown immediately as a preview while decoding refines to the exact frame.
- **Audio output & clock**: by default opens `audio_out::AudioOut::open` (`buffer_ms = 40` for fast post-seek audio start; falls back seamlessly to a real-time silent device when no audio hardware is attached). `Player::close()` pauses and flushes immediately and closes the OS audio unit on a background thread so Bluetooth teardown never blocks the UI thread.
- **Deterministic testing without a physical speaker**: pass `audio_out: Some(audio_out::AudioOut::open_fake(...))` to test the real `audio_out` pipeline, or `audio_sink: Some(FakeAudioOut::new(..., virtual_clock = true))` to drive instant virtual-time tests (A/V sync, buffering, rate changes, seeks, and device loss).
