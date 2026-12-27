| With `Fibers`, waiting for a `Mutex` that a thread took before the first such `Io` opened could stop every task on the waiting thread | The other tasks go on | Use Pion 0.2.1 or later for `Fibers` |
| 用 `Fibers` 时，如果一个线程在第一个这样的 `Io` 打开前就拿了 `Mutex`，等这把锁的任务可能让它所在的线程上所有任务都停下来 | 别的任务能继续跑 | 用 `Fibers` 请装 Pion 0.2.1 或更新的版本 |
