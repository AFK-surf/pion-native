# Working on `packages/ffmpeg_devices` (for agents)

These rules come on top of those in the `AGENTS.md` at the root of the repository. The C part lies in `packages/ffmpeg/native`, whose rules are in `packages/ffmpeg/AGENTS.md`.

## FFmpeg devices (`packages/ffmpeg_devices`, `packages/ffmpeg/native/pion_ffmpeg_device.h`, `pion_ffmpeg_clock.h`)

- the package lists devices, asks for permission and registers `libavdevice`, or on macOS the four functions that read (`pion_ffmpeg_system.h`; its `size` guards against two versions that do not fit); all else lies in the bridge of `ffmpeg`, which must link neither. On Linux and Windows `libavdevice` is the system's, so the rest of FFmpeg has to be as well: whatever uses this package there writes `prebuilt = "none"`, and does not link without it. macOS goes past FFmpeg's `avfoundation` because that waits for a picture without end or interrupt, since 9.1 at every read, and lost sound without a word before.
- `pion_ffmpeg_devices_mac.m` copies in the system's thread, which only has a few buffers to lend, turns the session's times into ours there and then, and never waits in `read`.
- `stop` ends the callbacks before the session, never the other way round: a callback asks the session for its clock, and the session may wait for the callback.
- A screen comes in the colours of video whatever is asked for, so `readColours` has ColorSync make a table back to sRGB; that needs RGB, never NV12. It uses `AVCaptureScreenInput`: no SDK up to macOS 26 calls it deprecated, and unlike ScreenCaptureKit it gives pictures while nothing changes. If an SDK does, `-Werror` in CI says so.
- Never let a caller name a format or an option of FFmpeg beyond `SOURCES`, `is_device_id` and `grab_options`: some devices read files or reach other machines.
- A thread for each device opens, reads and closes it, and nobody else touches its `AVFormatContext`, since a read of `pulse` cannot be interrupted; `capture_t` is held by the reader and by the threads, and its lock is a leaf.
- What a device calls a time becomes one of our clock in `clock_to_mono` alone, by the kind in `SOURCES`; the time of day may be set at any moment, so it is compared anew for each packet.
- Second 0 is when every device had given something (`capture_start`).
- The times of `pulse` and `alsa` are averaged by FFmpeg and wrong in the first second (`averaged`), and `dshow` gives several packets at once (`is_held`): `grab_hold` keeps that second, `grab_settle` counts back by samples. When the time of day is set, averaged times are worth nothing; the delay known by then stands in, and one that is not known yet is learned anew, never taken as it is (`clock_learn`).
- A screen has the time in the middle of its copy, less half a picture (`is_looked_at`).
- Sound is never moved packet by packet: `pace_hear` lays a line through the times and learns how wrong the card's clock is, `swr_set_compensation` corrects by that and at most `PACE_MOST` more, and only what is far off, or less far for half a second, becomes silence or a cut (both counted), so that what `read_frame` gives has no gap and its samples alone say the time.
- A device is silent by its own last packet, and whoever still runs finds that out for all (`capture_tick`), since one that hangs in its driver cannot.
- Each loss goes into its own counter; silence stands in for sound that was dropped.
- An end (`capture_end`) is one moment for all devices: each goes on until it has given what lies before, and an error of one ends the others so, or one that still works would keep the recording going.
- `gdigrab` does not say its size: a screen always needs one.
- `pion_ffmpeg_device_test.c` plays devices with clocks of their own (`pion_ffmpeg_fake.h`) in time that is only counted, three minutes of each case, and all ten with `PION_FFMPEG_DEVICES_LONG=1` (run that after a change to the clocks); `pion_ffmpeg_devices_test.c` reads the real screen and sound of the machine, in CI under `scripts/devices-test.sh`, on Windows (`ffmpeg-windows.yml`) and on macOS (`ffmpeg-devices-macos.yml`).
- GitHub's Macs have a microphone that hears nothing, so there only the length of the sound is checked; `PION_FFMPEG_DEVICES_LOOP` names one that hears what is played (BlackHole), to be run by hand after a change to the times.
- No CI machine has a camera or a microphone: say in the README what was tried by hand, and on what.
