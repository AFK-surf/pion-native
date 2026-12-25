# ffmpeg_player

基于 `packages/ffmpeg`、`packages/ffmpeg_stream` 与 `packages/audio_out` 的 Pion 本机音视频播放器核心库。

传入本地文件、内存字节、自定义 `ffmpeg::Feed` 或 HLS/DASH `ffmpeg_stream::Stream`，即可自动管理后台解码、音频输出、音画时钟同步、变速不变调（`atempo`）、合并精准跳转、字幕与音轨切换，且不阻塞 UI 线程。

## 快速开始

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
  // 在 UI 帧循环中非阻塞轮询：
  match p.picture() {
    ffmpeg_player::PictureResult::New(frame) => {
      // 将 `frame.rgba`（frame.width x frame.height）上传到 GPU 纹理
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

## 设计保证

- **音频为主时钟**：视频显示时刻对齐 `AudioClock::position_frames`（或通过 `position_at(vsync_mono_us)` 预测下一次垂直同步）；纯视频输入自动回退到单调系统时钟。
- **音频落后数秒也不饿死**：
  - `Player::open`（本地文件）与 `Player::open_bytes`（内存字节）对音视频分别使用独立读取线程，视频队列满不会阻塞音频。视频解码队列按 `max_video_queue_bytes` 封顶（默认 **128 MiB**，最少保留 2 帧）以限制 4K 内存占用。
  - `Player::open_feed` 与 `Player::open_stream` 使用单读取线程 + 音频泵线程，音频缓冲偏低时动态扩展视频队列（上限 `max_video_queue_bytes`）。
- **UI 调用全非阻塞**：`picture()`、`subtitle()`、`state()`、`play()`、`pause()`、`seek()`、`set_rate()`、`set_volume()`、`select_audio()`、`select_subtitles()` 与 `close()` 均不阻塞在解码或 I/O 上。
- **合并跳转与长 GOP 预览**：连续快速 `seek()` 只解码最后目标；当最近关键帧早于目标超过 2 秒时，先立即展示关键帧预览，同时后台推进到精确目标帧。
- **声音输出与后台关闭**：默认调用 `audio_out::AudioOut::open`（默认 `buffer_ms = 40` 以缩短跳转后出声延迟；无声卡或拔掉设备时自动无缝退回实时静音时钟）。`Player::close()` 立即暂停并清空缓冲，将系统音频设备关闭放到后台线程执行，避免 macOS 蓝牙耳机释放阻塞界面线程。
- **无物理扬声器的确定性测试**：可传入 `audio_out: Some(audio_out::AudioOut::open_fake(...))` 实测 `audio_out` 完整链路，或传入 `audio_sink: Some(FakeAudioOut::new(..., virtual_clock = true))` 进行瞬时虚拟时钟测试（音画同步、缓冲水位、变速、跳转、设备丢失）。
