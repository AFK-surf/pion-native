| In gVisor, which some services run containers in, closing a `Listener` did not wake whoever waited in `accept` there: they waited for ever | They get `Closed` at once, as on Linux | Nothing |
| 在 gVisor 里（有些平台用它来跑容器），关掉 `Listener` 叫不醒正在 `accept` 里等客户的，它们会一直等下去 | 马上得到 `Closed`，和在 Linux 上一样 | 不用改 |
