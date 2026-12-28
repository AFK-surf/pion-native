| On Linux and Windows, with `Fibers` and `cores=1`, `recv_timeout(0)` of a task found nothing in a `Channel` although threads without tasks waited to send there, if these had been waiting since before the first task used it | It gets their values | Nothing |
| 在 Linux 和 Windows 上用 `Fibers` 并写了 `cores=1` 时，如果第一个任务用到某个 `Channel` 之前，已经有不跑任务的线程等在那里发送，任务的 `recv_timeout(0)` 会当作没有东西可收 | 能收到它们的值 | 不用改 |
