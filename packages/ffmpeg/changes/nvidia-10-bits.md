| `h264_nvenc` failed for a 10-bit film and for pictures of 16 bits on a card that encodes H.264 in 8 bits only, as all but the newest do | It makes 8 bits there. `hevc_nvenc` keeps 10 | Nothing |
| 10 位的影片和每色 16 位的画面，交给 `h264_nvenc` 会失败：除了最新的几款，显卡的 H.264 只能编 8 位 | 在这种显卡上编成 8 位。`hevc_nvenc` 保留 10 位 | 不用改 |
