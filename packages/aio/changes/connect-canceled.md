| On Windows a `connect` that was canceled at the moment when its `Io` was shut down returned `Closed`, and no later call told of the cancel either | It returns `Canceled`, as on the other systems | Nothing |
| 在 Windows 上，`connect` 还在等的时候，如果取消和关掉它的 `Io` 恰好同时发生，返回的是 `Closed`，后面的调用也不会再告诉任务它被取消了 | 返回 `Canceled`，和别的系统上一样 | 不用改 |
