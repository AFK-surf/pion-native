| A debugger could show a thread's stack but miss tasks waiting on other stacks | [`aio-tasks`](#from-gdb-or-lldb) in GDB or LLDB lists them in a stopped program or a core file | Nothing |
| 调试器能看到线程的调用栈，却可能漏掉在其他栈上等待的任务 | 在 GDB 或 LLDB 里用 [`aio-tasks`](#在-gdb-或-lldb-里看) 就能列出暂停的程序或 core 文件里的任务 | 不用改 |
