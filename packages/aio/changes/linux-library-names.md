| A Pion shared library on Linux could show only addresses in task reports even when the library had names | Both `io.tasks()` and the signal report read names from the loaded library | Rebuild the library and keep its `.so` readable |
| 在 Linux 上，Pion 动态库里有函数名，任务列表却只显示地址 | `io.tasks()` 和信号打印都从加载的动态库里读函数名 | 重新编译动态库，保留可读的 `.so` 文件 |
