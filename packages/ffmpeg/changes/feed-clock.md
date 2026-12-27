| On a `Feed`, skipping late pictures could skip the next recording too | A picture that starts more than a second before the last one ends clears the threshold set by `Reader::set_video_skip_before` | Nothing |
| 用 `Feed` 拼接录像时，跳过迟到的画面可能把下一段也跳过去 | 如果一帧比上一帧的结束时间早了超过一秒，读取器会清除 `Reader::set_video_skip_before` 设的门槛 | 不用改 |
