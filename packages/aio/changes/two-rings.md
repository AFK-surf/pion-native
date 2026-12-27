| On a thread working for two or more `Io`s with several cores, tasks that kept waking each other could keep a ready task waiting for ever | The thread gives the tasks in line their turns even when several groups keep sending messages | Nothing |
| 一条线程同时给多个多核 `Io` 干活时，不断互相唤醒的任务可能让已经排好队的任务一直等下去 | 即使多个组一直在发消息，排好队的任务也能轮到 | 不用改 |
