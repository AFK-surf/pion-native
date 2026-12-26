| With several cores and no memory for another stack, a group could wait forever even after its tasks woke up | The woken tasks get their turns and can give their stacks to those that have yet to begin | Nothing |
| 多核运行时，如果没有内存再开一个栈，即使任务已被唤醒，任务组也可能一直等下去 | 已唤醒的任务能继续运行，结束后把栈让给还没开始的任务 | 不用改 |
