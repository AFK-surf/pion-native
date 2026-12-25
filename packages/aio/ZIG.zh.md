# 和 Zig `std.Io` 对照

只比 Linux。Zig 的行号都指 0.17.1 正式版的 `lib/std/`。这一版的 `Io.Evented` 在 Linux 上编译不过（`Io/Uring.zig:2405`、`:2528` 用到了不存在的 `net_accept`），所以速度取自开发版 0.18.0-dev.2015；完整的表在 [README](README.zh.md#fibers-测过什么)。

## 怎么做的

| 事情 | Zig | 这个包 | 谁更好 |
| --- | --- | --- | --- |
| 换实现，业务代码不变 | 函数都收一个 `Io`，里面是一张函数表（`Io.zig:51`） | 函数都收一个 `Io`，用哪种实现记在 C 里 | 一样 |
| 默认用什么 | `main` 拿到的是线程版（`start.zig:814`），要用 io_uring 得自己换 | `Auto`：`Batch` 走 io_uring，不能用时退回 epoll；普通调用和任务仍是线程，`Fibers` 要自己选 | 各有一半：我们的 `Batch` 会自动选，任务两边默认都是线程 |
| 任务等 IO 时 | `Evented`：把栈切走，线程去做别的（`Io/fiber.zig:29`） | `Fibers`：一样 | 一样 |
| 用上多个核 | 每个核一条线程、一个环；闲的线程去别人那里拿任务（`Io/Uring.zig:935-960`） | 一个 `group` 只用一个核 | **Zig 更好**：两个核、100 个客户时，每秒回答数是我们的约 1.7 倍。**要学** |
| 几千个连接，单核 | 收数据直接交给环 | 轮到这个任务时才去收，数据不会早早读进来放着 | 我们更好：5000 个客户跑满时，比手写 epoll 多 7%，Zig 多 33%–51% |
| 小块读写文件 | 都交给环（读 `Io/Uring.zig:5754`，写 `:5801`） | 不用等的当场做完，要等的才交给环 | 我们更好：写 4 KB 是 1.4–3.5 微秒，Zig 约 16.5 微秒 |
| 任务的栈 | 60 MiB，用多少占多少（`Io/Uring.zig:256`）；没找到越界保护 | 8 MiB，用多少占多少；越界时报错并结束程序 | 我们更稳；要很深的栈时 Zig 更宽裕 |
| 取消 | 下一次等待时返回 `error.Canceled`；还能暂时挡住取消（`Io.zig:1471`） | 下一次等待时返回 `Canceled`；没有「暂时挡住」 | Zig 多一样。先不学，等有人用到再加 |
| 锁和队列 | 用 `Io` 自己的一套，等待时能被取消 | 就用 Pion 的 `Mutex`、`Channel`，不用学新的；但等待时不能取消 | 各有长短 |
| 测试 | 有一个所有操作都报错的 `Io.failing`（`Io.zig:2718`） | `Fake`：测试决定收到什么、谁先完成、什么时候出错 | 我们更好 |
| 能不能监听端口 | `Evented` 还不能，线程版可以 | 都可以 | 我们更好 |

`Fibers` 目前是试验。它的限制（长时间计算会堵住同一线程的其他任务等）写在 [README](README.zh.md#fibers试验) 里。

## 同一个小程序

同时下载几个文件，有一个失败就停掉其余的。完整代码在 `examples/fetch`：[Pion](examples/fetch/src/main.pion)、[Zig](examples/fetch/fetch.zig)。两个程序连同一个测试服务器，结果相同：三个文件各要 0.3 秒，一共 0.32 秒；其中一个在 0.2 秒时失败，两边都在 0.23 秒内停下并报错，不等另外两个要 8 秒的。

下面是「一起下载，失败就停」这一段。Pion：

```pion
let _ = io.all(names, fn(name) { fetch(io, port, name) })?
```

Zig：

```zig
const Done = union(enum) { file: @typeInfo(@TypeOf(fetch)).@"fn".return_type.? };
const results = try gpa.alloc(Done, names.len);
defer gpa.free(results);
var all: Io.Select(Done) = .init(io, results);
defer all.cancelDiscard();
for (names) |name| try all.concurrent(.file, fetch, .{ io, port, name });
for (names) |_| try (try all.await()).file;
```

用户要懂的东西：

| | Pion | Zig |
| --- | --- | --- |
| 一起做，失败就停 | `io.all`，1 个 | `Select`、装结果的 union、一块够大的结果缓冲（小了会死锁，`Io.zig:1623`）、`concurrent`、`await`、`cancelDiscard`，6 个 |
| 下载一个文件 | 自己的缓冲区、写到文件的哪个位置，2 个 | reader / writer、它们的缓冲区、`flush`、真正的错误要去 `.err` 里取、`defer` 关闭，5 个 |
| 分配内存 | 不用管 | 分配器，1 个 |

**我们多出来的，能不能去掉：**

- **「等最先结束的那个」要自己拼 `Channel`**：去掉了。原来要用 `group`、`concurrent`、`Channel`、`cancel_group` 四样，现在是一个 `io.all`。
- **手动关闭**：去掉了。最后一个用它的人放手，连接和文件就自动关上，中途出错也一样，所以上面的下载只有一个函数。Zig 要在每个打开的地方写 `defer`。
