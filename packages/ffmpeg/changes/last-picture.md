| In an MPEG-4 Part 2 film, a seek past the end could make `read_step` report the last picture again with an earlier time (FFmpeg 6.1 and 7.1) | `read_passed` gives that picture at the same time as when reading from the beginning | Nothing |
| MPEG-4 Part 2 视频跳过片尾后，`read_step` 可能重复报告末张画面，第二次给出的时间还更早（FFmpeg 6.1 和 7.1） | `read_passed` 给出的末张画面时间与从头播放时一致 | 无需改动 |
