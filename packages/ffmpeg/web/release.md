FFmpeg for the browser and an engine on top of it: open a local video, show it, play it, cut it, export an MP4 or a GIF. Nothing is uploaded.

`npm install` takes the address of the `.tgz`; the `.zip` holds the same files. [How to use it](https://github.com/AFK-surf/pion-native/tree/main/packages/ffmpeg/web), [中文说明](https://github.com/AFK-surf/pion-native/blob/main/packages/ffmpeg/web/README.zh.md).

The code is MIT. `dist/ffmpeg-core.wasm` contains FFmpeg under the LGPL 2.1 or later: its source is the `ffmpeg-*.tar.xz` below, what is changed in it is in `patches/` of the package, and `packages/ffmpeg/web/build.sh` at this tag builds it.
