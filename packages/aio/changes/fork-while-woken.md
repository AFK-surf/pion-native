| In the child of a `fork`, whoever left a group from before it could stay there for ever, with a whole core, if another thread of the parent had just woken a task of that group and was not done with that | It leaves | Nothing |
| 在 `fork` 出来的子进程里离开一个组时，如果这个组是分出来之前打开的，而分出来的那一刻父进程的别的线程刚叫醒组里的一个任务、还没忙完，就再也离不开，还一直占满一个核 | 能正常离开 | 不用改 |
