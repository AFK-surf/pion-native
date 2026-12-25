# `examples/player` — Invar Desktop Video Player

A cross-platform desktop video player built with `packages/ffmpeg_player` and [Invar](https://github.com/AFK-surf/invar) (macOS Metal+AppKit, Linux GTK4+EGL/GLES3, Windows Win32+D3D11).

## Features
- **Open any local media**: pass a file path on the command line, run without arguments to open the native file picker, press `Cmd+O` / `Ctrl+O`, or drag and drop a file onto the window.
- **Direct GPU frame upload**: decoded RGBA8 frames are uploaded via `ui::ShaderTarget::upload_rgba` and displayed with `ui::shader_view`.
- **Display-timed video presentation**: calls `Player::picture(at_mono_us=...)` using Invar's next-frame target timestamp (`ui::clock_now() - hostapi::now()`) when the host provides a display-link lead time, falling back to `None` (current clock) otherwise.
- **Zero blocking I/O on the render thread**: media opening runs on `ui::Worker`, while the active 60 Hz frame timer polls non-blocking `Player::picture()` and `Player::state()`.
- **Audio-only media**: files without a video stream keep the title bar and floating controls visible instead of auto-hiding to a blank window.

## Controls & Shortcuts
- `Space` or click video: Play / Pause
- `Left` / `Right`: Seek −5 s / +5 s
- `Up` / `Down`: Volume +5% / −5%
- `M`: Mute / Unmute
- `[` / `]`: Playback speed (`0.5×`, `1×`, `1.5×`, `2×`)
- `F` (`Esc` to exit): Toggle fullscreen
- `Cmd+O` / `Ctrl+O` or drag and drop onto the window: Open file
- Bottom HUD: Play/Pause, timeline scrubber with timestamp bubble, volume/mute, speed menu, subtitle track menu (shown when the file has subtitle tracks), and fullscreen toggle.

## Run
```sh
pionc run examples/player -- /path/to/video.mp4
```

Or launch without arguments to pick a file from the native file dialog:
```sh
pionc run examples/player
```
