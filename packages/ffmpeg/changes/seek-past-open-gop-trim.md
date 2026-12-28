| If an MP4 or MOV edit hides a keyframe in an open GOP, `Reader::seek` past the last picture of that edit could reach the end without returning a picture | It returns the last picture visible at the requested time | No change needed |
| MP4 或 MOV 的编辑列表隐藏了开放式 GOP 中的关键帧时，调用 `Reader::seek` 跳到这一段最后一张画面之后，可能直接到达片尾，取不到画面 | 返回截至所求时刻最后一张可见的画面 | 不用改 |
