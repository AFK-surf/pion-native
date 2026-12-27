| On Windows with `Fibers`, when several tasks waited to read from one connection, only one might wake up even when there was enough data for all of them or the peer had closed | All of them get their turn to read | Nothing |
| 在 Windows 上用 `Fibers` 时，几个任务同时等着读同一条连接，即使数据够每个任务读，或对端已经关闭，也可能只有一个任务醒来 | 每个任务都会醒来试着读 | 不用改 |
