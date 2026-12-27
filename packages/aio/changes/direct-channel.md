| Each call to `io.take` or `io.put` told the runtime separately that a cancel could end the wait | One call checks for a cancel and passes the value through the channel | Use Pion 0.2.1 or later. The calls in your program stay the same |
| `io.take` 和 `io.put` 每次收发前，都要另调一次函数，说明这次等待可以取消 | 一次调用就能检查取消、收发消息 | 用 Pion 0.2.1 或更新的版本。程序里的写法不用改 |
