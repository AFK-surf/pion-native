| On Linux a program for which the processor keeps a shadow stack crashed with the first task of `Fibers` | `Fibers` answers `Unsupported`, `why_not()` says why, and with `PION_AIO_TASKS=fibers` `Auto` takes threads | Nothing |
| 在 Linux 上，打开了处理器「影子栈」的程序，`Fibers` 的第一个任务一跑就崩 | `Fibers` 返回 `Unsupported`，原因看 `why_not()`；设了 `PION_AIO_TASKS=fibers` 时，`Auto` 改用线程 | 不用改 |
