# ffmpeg_devices: every public type and function

<!-- Written from src/ by `pionc run packages/aio/e2e/docs -- write`. Do not edit it here. -->

How they work together, with examples: [README.md](README.md), [中文说明](README.zh.md).

## What there is

- **[Devices](#devices)**
  - Types: [`Kind`](#kind), [`Device`](#device), [`Access`](#access), [`DeviceOptions`](#deviceoptions)
  - Functions: [`access`](#access-1), [`ask_access`](#ask_access), [`list`](#list), [`device_options`](#device_options), [`open`](#open)

## Devices

### `Kind`

```pion
pub enum Kind {
  Camera
  Microphone
  Screen
}
```

### `Device`

```pion
pub val struct Device {
  pub kind : Kind
  /// For `open`. It stays the same as long as the device is plugged in; do not take it apart.
  pub id : String
  /// For people: `HD Webcam C920`.
  pub name : String
  /// The one the system prefers; for cameras under Linux the first.
  pub is_default : Bool
  /// Size of a screen in pixels; 0 for others.
  pub width : Int
  pub height : Int
}
```

A device that is there now.

### `Access`

```pion
pub enum Access {
  Allowed
  /// The system or its user said no. `ffmpeg::FfmpegError::Other(ffmpeg::NO_ACCESS).message()` says where to change it.
  /// Of a screen macOS does not tell whether anybody was asked yet: `ask_access` asks if not.
  Denied
  /// Camera or microphone under macOS: nobody was asked yet. `ask_access` does.
  NotAsked
  /// Nothing here can: another system, or a screen of Wayland.
  Unsupported
}
```

What this program may do.

### `access`

```pion
pub fn access(kind : Kind) -> Access
```

Whether devices of this kind may be used. Asks nobody and opens no device for long.

### `ask_access`

```pion
pub fn ask_access(kind : Kind) -> Result[Access, ffmpeg::FfmpegError]
```

Lets macOS show its question whether this program may use devices of this kind, if it was not answered before. Does not wait for the person: the result is what `access` says now, so ask that again later. The screen can be read only after the program was started anew. Other systems have no such question: there this is `access`.

`ffmpeg::NO_PURPOSE` when an app does not say in its `Info.plist` what it wants the camera or the microphone for: macOS would end it for asking.

### `list`

```pion
pub fn list(kind : Kind) -> Result[Array[Device], ffmpeg::FfmpegError]
```

The devices of that kind; none is an empty list. Microphones include what Linux calls monitors: what the machine itself plays.

### `DeviceOptions`

```pion
pub val struct DeviceOptions {
  /// Size of the pictures. 0 is all of a screen, and what a camera likes. H.264 and most others only take even numbers,
  /// so with 0 a screen of an odd size lacks its last column or row. A camera that does not have the size is
  /// `ffmpeg::DEVICE_MODE`; it never gives another one instead.
  pub width : Int
  pub height : Int
  /// Pictures a second, as a fraction. 0 is what a camera likes, and 30 for a screen.
  pub fps_num : Int
  pub fps_den : Int
  /// Of a screen: the corner of the part to take, from the screen's own, with `width` and `height`.
  pub x : Int
  pub y : Int
  /// Of a screen: draw the mouse pointer.
  pub cursor : Bool
  /// Samples a second and channels of the microphone. 0 is what the system likes.
  pub sample_rate : Int
  pub channels : Int
  /// Gives the sound that much later. A camera needs some time from the light to the picture, 30 to 100 ms, and does
  /// not say how much; here the program makes up for it. Below 0, earlier.
  pub audio_delay_ms : Int
  /// How long a device may give nothing before that is the error `ffmpeg::DEVICE_SILENT`.
  pub silent_ms : Int
}
```

How to open devices. Make one with `device_options`.

### `device_options`

```pion
pub fn device_options(width : Int, height : Int, fps : Int) -> DeviceOptions
```

Pictures of that size and rate (0 as in `DeviceOptions`), with the mouse pointer, and an error after 5 seconds of nothing.

### `open`

```pion
pub fn open(
  options : DeviceOptions,
  video : Option[String] = None,
  audio : Option[String] = None,
  read : ffmpeg::ReadOptions = ffmpeg::read_options(),
) -> Result[ffmpeg::Reader, ffmpeg::FfmpegError]
```

Opens a camera or a screen (`video`), a microphone (`audio`), or one of each, by their `Device.id`. Both are on one clock: time 0 is when both had something to give, and the sound is kept beside the pictures from then on.

`read_frame` waits for what comes next. `Reader::end_capture` ends a recording with nothing lost; `close` ends it at once, also on another thread, and returns when the devices are free again. A device that is unplugged is `ffmpeg::DEVICE_GONE`.
