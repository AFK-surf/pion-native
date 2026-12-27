| On Linux arm64 with position-independent code, a complete stack in `io.tasks()` could end with `...` | Looking up a thread-local variable no longer looks like the start of a task. A malformed symbol name cannot shorten the preceding line either | Nothing |
| 在 Linux arm64 上用位置无关代码编译时，`io.tasks()` 里完整的调用栈也可能以 `...` 结尾 | 现在能分清读取线程局部变量和调用任务。截断格式有误的符号名也不会改到上一行 | 不用改 |
