# aio

[English](README.md) · [完整接口清单：每个类型和函数的签名、错误、缓冲区归谁（英文）](API.md)

一套接口管网络连接、文件和并发任务，底层实现可以换，思路来自 Zig 的 `std.Io`（两边的对照见 [ZIG.zh.md](ZIG.zh.md)）。程序拿到一个 `Io` 就用，从不过问它底下怎么做。

**今天，io_uring、epoll、kqueue 和 IOCP 只用在[批量操作 `Batch`](#批量操作) 上。** 普通调用（`io.recv(c, buf)`）和任务在这几种实现上都一样：要等待的调用会占住它的线程，每个任务就是一个线程。在它们之间换，不会让普通调用变快，也不会让一台机器装下更多任务。要服务几千个连接，请写批量操作。唯一的例外是还在试验的 [`Fibers`](#fibers试验)。

## 从这里开始

一个完整的程序：自己连自己，发一句 "hello"，再把收到的打印出来。

```pion
import "aio"

fn hello(world : World) -> Result[Unit, aio::IoError] {
  let io = aio::Io::open(world)?
  let l = io.listen("127.0.0.1", 0)?
  let client = io.connect("127.0.0.1", io.port(l)?)?
  let server = io.accept(l)?
  io.send(client, "hello".to_bytes())?
  let buf = Bytes::new(64)
  let n = io.recv(server, buf)?
  io_println(world, buf.slice(0, n).to_string())
  io.shutdown()
}

pub fn main(world : World) -> Int {
  match hello(world) {
    Ok(_) => 0
    Err(e) => {
      io_eprintln(world, e.message())
      1
    }
  }
}
```

```sh
pionc init --template cli demo
cd demo
pionc add aio --registry https://github.com/AFK-surf/pion-native.git
printf '\n[native]\nallow_deps = ["aio"]\n' >> pion.toml   # 它带有 C 代码，要在程序里写明允许
# 把上面的程序放进 src/main.pion
pionc run .
```

Pion 本身在这里：[AFK-surf/pion](https://github.com/AFK-surf/pion)。

底层用哪种实现，只在打开 `Io` 的那一行决定，程序其余部分不用改（但普通调用和任务也不会因此变快，见上文）：

```pion
let chosen = aio::Io::open(world)? // the library chooses
let yours = aio::Io::open(world, backend=aio::Backend::Epoll)? // or you do
let scripted = aio::Fake::new().io() // or a test writes down what happens
```

三行分别是：由库来选；你自己指定；测试用的假实现，发生什么由测试写好。

| 实现 | 怎么做 |
| --- | --- |
| `Uring` | 批量操作走 Linux 的 io_uring |
| `Epoll` | 批量操作走 epoll，不在内存里的文件交给线程池 |
| `Kqueue` | 批量操作走 macOS 和 iOS 的 kqueue，文件交给线程池 |
| `Iocp` | 批量操作走 Windows 的完成端口，文件交给线程池 |
| `Threads` | 每个要等待的操作占一个线程 |
| `Single` | 只用调用它的那个线程，后台什么都不跑 |
| `Fibers` | 试验中，只有 Linux：一个线程上跑很多任务，所有等待都走 io_uring |
| `Fake` | 没有内核、网络和磁盘：收到什么、谁先完成，都由测试决定 |

Linux 有 `Uring`、`Epoll` 和 `Fibers`（x86-64 与 arm64），macOS 和 iOS 有 `Kqueue`，Windows（10 及以后）有 `Iocp`；`Threads` 和 `Single` 这几个系统都有。指定了别的系统的实现，会得到 `Unsupported`。Android 上能编译，但每次 `Io::open` 都返回 `Unsupported`；`Fake::new` 在那里会 panic 并说明原因。目前程序还不能插入自己写的实现。

## 直接调用和任务

直接调用做完才返回，用的是你自己的 `Bytes`：

```pion
fn serve(io : aio::Io, l : aio::Listener) -> aio::IoError {
  io.group(fn(g) {
    let why = accept_loop(io, l, g)
    io.cancel_group(g)
    why
  })
}

fn accept_loop(io : aio::Io, l : aio::Listener, g : Option[Scope]) -> aio::IoError {
  while true {
    match io.accept(l) {
      Ok(c) => {
        // No room for another task: this client is turned away, the others go on.
        if io.concurrent(g, fn() { echo(io, c) }) is Err(_) {
          io.close(c)
        }
      }
      Err(e) => {
        // Out of descriptors or memory for now; anything else ends the service.
        if !e.busy() || io.sleep(50L) is Err(_) {
          return e
        }
      }
    }
  }
  aio::IoError::Closed
}

fn echo(io : aio::Io, c : aio::Conn) -> Unit {
  let buf = Bytes::new(4096)
  while io.recv(c, buf) is Ok(n) && n > 0 {
    if io.send(c, buf, len=n) is Err(_) {
      break
    }
  }
  io.close(c)
}
```

几件事一起做，有一件失败就停掉其余的：

```pion
let sizes = io.all(files, fn(f) { io.size(f) })?
```

`all` 按原来的顺序返回每件事的结果，多少件都行。一有错误就停掉其余的，等它们都结束后返回这个错误。

- `group` 会等里面启动的所有任务结束。
- `async(g, f)` 可能在返回前就把 `f` 跑完，也可能让它和你同时跑。
- `concurrent(g, f)` 保证 `f` 和你同时跑，做不到就返回 `NoConcurrency`；系统开不出线程时返回 `Os(11)`（`busy()` 为真）。只要 `f` 可能要等你，就用它。
- `wait(future)` 取结果；`cancel(future)` 先请任务停下，再取结果。任务会从下一个需要等待的调用得到一次 `Err(Canceled)`，然后照常返回。只有对任务自己所属的 `Io` 的调用才算。
- `e.busy()` 表示机器暂时缺什么，稍等再试。`accept` 的其他错误都表示这个监听结束了。一个客户出错，不该让整个服务停下。
- `blocking(f)` 用来包住会阻塞或很吃栈的调用（SQLite、FFmpeg），`check()` 用在长时间的计算里。现在就用上：今天它们没有代价，等任务不再是线程时程序仍然正确。

**目前每个任务就是一个线程**，`Fibers` 除外。 `tasks~` 限制同时运行多少个，不写就是 1024。要同时服务几千个连接，请用批量操作。

## 批量操作

一个线程里同时进行很多操作。缓冲区归这一批所有：交出去之后你手里的值就作废，事件会把它带回来，操作失败时也一样。

```pion
let b = io.batch(ops=64, buf_size=16384)?
let _ = b.read_at(file, 0L, b.buf()?, tag=1L)?
let _ = b.read_at(file, 16384L, b.buf()?, tag=2L)?
while b.pending() > 0 {
  for d in b.wait()? {
    match d.event {
      aio::Event::Read(_, at, buf, Ok(n)) => {
        b.copy_out(buf, n, into, to=at.to_int())?
        b.free(move buf)
      }
      aio::Event::Read(_, _, buf, Err(_)) => b.free(move buf)
      _ => ()
    }
  }
}
b.close()
```

- 同一个连接上同一方向的操作，按提交的顺序进行；其余的谁先完成不一定。
- 一个 `accept` 只接进一个客户。想一次接进多少，就同时挂多少个，比如 64 个：客户一起涌来时它们会一起完成，`wait` 把它们和别的事轮流交出，不会让人在门口等里面的活都干完。
- `cancel(op)`：这个操作仍然会报告一次；如果它更快，报告的就是它的结果。
- `close` 会等到系统放开所有缓冲区。
- `ops` 限制的是不带缓冲区的操作（`accept`、`connect`、`sync`、`timer`、`recv_all`）有多少个，缓冲区也正好有这么多块。所以只要手里有一块缓冲区，就一定能用它再开始一个操作。
- `examples/echo` 是一个完整的服务器，三种写法都有：`pionc run packages/aio/examples/echo -- auto standing 7000`

### 一个连接只挂一次接收

`recv_all(c)` 只提交一次，之后每来一段数据就给一个 `Received`，每段都装在这一批的一块缓冲区里。还没有数据的连接不占缓冲区；用 io_uring 时，它比每条消息挂一次 `recv` 省处理器，用别的实现时两者一样（只在 Linux 上测过，数据见下文）。每种实现上的用法和结果都一样：

```pion
aio::Event::Received(c, buf, Ok(n)) if n > 0 => {
  if b.send(c, move buf, len=n, tag=d.tag) is Ok(_) {
    all.sending[who] = all.sending[who] + 1
  } else {
    io.close(c) // the receive ends with `Closed`
  }
}
aio::Event::Received(c, _, _) => {
  // The client has finished, or was lost: the last event of its receive.
  all.receiving[who] = false
  all.settle(io, c, who)
}
aio::Event::Sent(c, buf, sent) => {
  b.free(move buf)
  all.sending[who] = all.sending[who] - 1
  if sent is Err(_) {
    io.close(c)
  }
  all.settle(io, c, who)
}
```

- 最后一个事件不带数据：`Ok(0)`（对端发完了）或 `Err`。在这之前，`pending()` 一直把它算在内。
- **它会跑在你的回答前面。** 对端发完的事件到来时，可能还有 `send` 没发完，这时 `close` 会把回答截断。要像这里的 `settle` 一样，等最后一个 `Sent` 之后再关。一次只挂一个 `recv` 时不会遇到这个问题。
- 每块缓冲区都要还。一块空的都没有时，接收会暂停：数据不会丢，对端只是慢下来，还回一块就自动继续。如果也没有别的事能让不限时的 `wait` 醒来，它会返回 `Full`，不会永远等下去。忘了还，编译器发现不了。
- 这期间在同一个连接上再挂一个接收，会被拒绝（`Invalid`）。
- `cancel` 或 `close` 之后，已经收到的数据仍会先交出，然后才是结束。

## Fibers（试验）

```pion
let many = aio::Io::open(world, backend=aio::Backend::Fibers, tasks=20000)?
```

打开时写成这样，上面那个服务器一个字都不用改，就能用一个线程服务几千个客户，所有等待都交给 io_uring。每个任务有自己的栈，并且一直留在打开那个 `group` 的线程上。它等待时别的任务接着跑：等这个库的调用时是这样，等 Pion 自己的 `Channel`、`Mutex`、`scope` 和 `sleep_ms` 时也是这样。`Auto` 不会选它，以后它可能改动或取消。试用之前要知道：

- **一个 `group` 的活全由一个线程干。** 两个任务不会同时计算；需要的话，用 `spawn` 开几个线程，各自打开 `group`。
- **不等待的任务会挡住别的任务**：长时间的计算（里面调用 `io.check()` 就会让一让），以及会睡住的 C 库，比如 SQLite。把这类活交给单独的线程（`spawn`），再用 `Channel` 等结果；`blocking` 目前还帮不上忙。一个任务占住线程满 5 秒，stderr 上会有一行提示。
- `#thread_local` 的值属于线程，所以同一个线程上的任务共用它；C 库存在线程里的东西也一样。
- 你的任务一等待，别的任务就可能插进来跑。`Mutex` 照样能把它们挡在外面。
- 每个任务有 8 MiB 的栈，和线程一样，用到多少才占多少内存。不够用时，程序会说明原因并退出，除非程序自己处理了 `SIGSEGV`。如果单个 C 函数自己的变量就超过 1 MiB，它可能越过栈底的保护区，写坏别的内存；普通线程也有这个问题。
- 没有开着任何用 `Fibers` 的 `Io` 时就被占住、至今没放的 `Mutex`，这个库并不知道。任务去拿它时，整个线程会一直睡到它被放开。所以先打开 `Io`。
- 文件：缓存里已有的读、不超过 64 KiB 并且经过缓存的写，都当场做完，因为小块写交给环大约要慢十倍；其余的在环里等。如果没写进硬盘的数据太多，系统会让写的人等。连续两次等了 1 毫秒以上，接下来 100 倍的时间里，写就改走环，之后再试。
- 每个任务占两段内存映射，而 Linux 默认只给一个进程 65530 段（`vm.max_map_count`），所以大约能开 32000 个任务。再多会返回 `Os(12)`。
- 任务被取消时，正在进行的文件读写仍会做完，和用线程时一样。
- 如果 io_uring 本身坏了，程序会退出：任务交出去的内存，内核可能还在写。
- AddressSanitizer 和 ThreadSanitizer 需要有人告诉它们栈换了。用 GCC 的 `-fsanitize=address` 或 `thread` 编译 C 部分时，这件事已经做好；别的同类工具没有试过。
- **程序必须由 `pionc` 链接。** Pion 自己的那些等待，是靠链接参数（`--wrap`，写在这个包的 `pion.toml` 里）转到这个库的。用别的方式链接的程序，`open` 会返回 `Unsupported`。因为这个参数，凡是用了这个包的 Linux 程序，每次调用 `Channel` 或 `Mutex` 都要多花 2 到 4 纳秒，不用 `Fibers` 也一样。

### `Fibers` 测过什么

和[下面](#测过什么)一样，只在 Linux 上测过：两种内核各用三台空闲的 GitHub 机器，除非表里写着两个核，服务端只用一个核；全部走本机回环，表里是九轮的中位数。同一个回显服务器，用 Pion 写的分别跑在 `Fibers`、`Threads` 上，或者写成 `Batch`；另有一个用 Zig 写的。等所有客户都接进来、各答过一次才开始计时。下面是每次回答所用的处理器时间，和用 C 手写的 epoll 循环相比。客户收到回答就立刻发下一条，处理器一直是满的；最后两行是每秒共发 4 万条：

| 连接数 | Linux | `Fibers` | `Threads` | `Batch`，`recv`，`Uring` | Zig 0.17.1 `Threaded` | Zig 0.18-dev `Evented` |
| --- | --- | --- | --- | --- | --- | --- |
| 100 | 7.0 | 少 10% | **多 75%** | 一样 | **多 45%** | **多 19%** |
| 100 | 6.8 | 少 7% | **多 79%** | 少 3% | **多 77%** | 多 8% |
| 5000 | 7.0 | 多 7% | **多 80%** | 一样 | **多 56%** | **多 51%** |
| 5000 | 6.8 | 多 7% | **多 56%** | 多 6% | **多 39%** | **多 33%** |
| 5000，没有跑满 | 7.0 | **多 15%** | **多 57%** | **多 12%** | **多 39%** | **多 21%** |
| 5000，没有跑满 | 6.8 | 多 1% | **多 56%** | 多 7% | **多 45%** | **多 12%** |

5000 个客户不停地说话时：

| 5000 个连接 | Linux | 手写 | `Fibers` | `Threads` | `Batch`，`recv`，`Uring` | Zig 0.17.1 `Threaded` | Zig 0.18-dev `Evented` |
| --- | --- | --- | --- | --- | --- | --- | --- |
| 一个核，每秒回答 | 7.0 | 9.9 万 | 9.2 万 | 5.5 万 | 9.8 万 | 6.3 万 | 6.4 万 |
| 一个核，每秒回答 | 6.8 | 8.1 万 | 7.5 万 | 5.2 万 | 7.6 万 | 5.8 万 | 5.9 万 |
| 一个核，最慢的 1% | 7.0 | 52 毫秒 | 56 毫秒 | 180 毫秒 | 52 毫秒 | 181 毫秒 | 81 毫秒 |
| 一个核，最慢的 1% | 6.8 | 63 毫秒 | 68 毫秒 | 222 毫秒 | 67 毫秒 | 1201 毫秒 | 88 毫秒 |
| 两个核，每秒回答 | 7.0 |  | 12.1 万 | 11.0 万 |  | 11.6 万 | 14.2 万 |
| 两个核，每秒回答 | 6.8 |  | 11.1 万 | 10.8 万 |  | 12.2 万 | 13.1 万 |
| 内存，含页表 | 7.0 | 2 MB | 65 MB | 113 MB | 29 MB | 1332 MB | 80 MB |
| 内存，含页表 | 6.8 | 2 MB | 65 MB | 113 MB | 29 MB | 1332 MB | 80 MB |

读写文件，每次 4 KB 所用的处理器时间；没有写 `direct` 的都经过页缓存：

| 每次 4 KB，微秒 | Linux | `pread`, `pwrite` | `Fibers` | `Threads` | Zig 0.17.1 `Threaded` | Zig 0.18-dev `Evented` |
| --- | --- | --- | --- | --- | --- | --- |
| 读内存里已有的，一次一个 | 7.0 | 0.6 | 0.9 | 0.8 | 0.7 | 1.1 |
| 读内存里已有的，一次一个 | 6.8 | 0.9 | 1.1 | 1.0 | 1.0 | 1.3 |
| 读内存里已有的，同时 32 个 | 7.0 | 0.9 | 0.9 | 1.0 | 1.0 | 1.1 |
| 读内存里已有的，同时 32 个 | 6.8 | 1.4 | 1.1 | 1.6 | 1.5 | 1.7 |
| 写，一次一个 | 7.0 | 3.5 | 3.5 | 3.3 | 3.2 | 16.5 |
| 写，一次一个 | 6.8 | 1.4 | 1.4 | 1.4 | 1.5 | 16.7 |
| 写，同时 32 个 | 7.0 | 12.7 | 3.5 | 12.9 | 13.0 | 13.9 |
| 写，同时 32 个 | 6.8 | 5.7 | 1.5 | 5.7 | 5.6 | 6.8 |
| `direct` 读，同时 32 个 | 7.0 | 8.0 | 3.7 | 8.3 | 8.1 | 6.1 |
| `direct` 读，同时 32 个 | 6.8 | 11.7 | 5.0 | 12.6 | 11.5 | 9.0 |
| `direct` 写，同时 32 个 | 7.0 | 9.3 | 3.7 | 8.9 | 9.0 | 5.6 |
| `direct` 写，同时 32 个 | 6.8 | 14.9 | 3.8 | 13.0 | 14.7 | 7.7 |

**比别人差的地方：**

- **多个核**：一个 `group` 只有一个线程，所以一个服务器最多用一个核。Zig 的 `Evented` 会把任务分到各个核上：两个核、100 个客户时，它每秒的回答数大约是 `Fibers` 的 1.7 倍。从内存里读也一样：32 个任务共用一个核，32 个线程却能用上所有的核。
- **和手写循环比**：5000 个客户跑满时，处理器时间多约 7%，没有跑满时最多多 15%；每个客户还要占约 13 KB 内存，手写几乎不占。
- **从内存里读一小块**：比 `pread` 多用 0.2 到 0.3 微秒：6.8 上约多六分之一，7.0 上约多四成。
- 各轮之间本来就差 10% 到 20%，所以几个百分点的差别不说明问题。6.8 上 5000 个客户跑满时多出的 7% 是中位数，单轮从少 10% 到多 59% 都有；三台机器各自算，是多 6%、6% 和 24%。

Zig 的 `Evented` 用的是开发版 0.18.0-dev.2015。它还不能监听端口，所以由一个普通线程替它接客户。正式版 0.17.0 和 0.17.1 的 `Evented` 在 Linux 上编译不过。

## 每种实现都保证什么

- 每个操作恰好结束一次。直接调用返回之后，或者事件把缓冲区还给你之后，再没有人会碰那块内存。
- 错误一样；短读的规则一样（`recv` 至少一个字节，对方发完了才是 0；`read_at` 只在文件末尾才会变短）；取消、关闭和超时的结果一样。`send` 和 `write_at` 要么全部做完，要么失败。
- 还没被接进来就放弃的客户会被跳过。
- `close` 从不等待。句柄马上作废，正在用它的调用以 `Closed` 结束，最后一个用完的人才真正关掉描述符。进行中的文件读写会做完。
- 每个句柄都带代数：过期的只会得到 `Closed` 或 `StaleBuffer`，绝不会碰到后来的新东西。

## 哪些地方不一样

| | `Uring` | `Epoll` | `Kqueue` | `Iocp` | `Threads` | `Single` |
| --- | --- | --- | --- | --- | --- | --- |
| `async` | 同时跑；没有名额时当场跑完 | 同左 | 同左 | 同左 | 同左 | 总是当场跑完 |
| `concurrent` | 可以，最多 `tasks` 个 | 同左 | 同左 | 同左 | 同左 | 总是 `NoConcurrency` |
| 批量里的网络操作 | 同时进行 | 同时进行 | 同时进行 | 同时进行 | 每个占一个线程，没有名额时返回 `NoConcurrency` | 同时进行 |
| 批量里的文件会不会挡住别的操作 | 不会 | 不会 | 不会 | 不会 | 不会 | 会 |
| `recv_all` 进行时预留的缓冲区 | 最多一半，且不超过 256 块（`ops=1` 或 Linux 6.14 以前没有）；最后一个 `recv_all` 结束前，这些用 `buf` 拿不到 | 没有 | 没有 | 没有 | 没有 | 没有 |
| 自己开的线程 | 没有（内核可能有） | 批量读取不在内存里的文件时，开一个线程池 | 批量里用到文件时，开一个线程池 | 批量里用到文件时，开一个线程池；`direct=true` 的读不用，写和 `sync` 仍然要用 | 每个等待中的操作一个 | 没有 |

顺序、速度、谁先谁后，处处都可能不同。如果程序需要两件事同时进行，就必须用 `concurrent` 或批量操作说清楚。

系统错误在每个系统上都用 Linux 的编号（`Os(104)` 是被对方重置），所以程序只需比较一次。没有对应编号的，是 20000 加上系统自己的编号。

在 macOS 和 iOS 上，不管用哪种实现：

- 系统没有「读写文件完成后通知」的办法，所以批量里的每个文件操作都交给线程，数据已在内存里也一样。最多同时进行 32 个。
- `sync` 会等到硬盘自己真正写完（`F_FULLFSYNC`），比 `fsync` 慢得多。
- `direct=true` 读写时绕过缓存，但缓存里已有的数据，系统仍可能拿来用。
- 不能打开块设备（返回 `Invalid`）。
- 除非改过系统设置（`kern.ipc.somaxconn`），一个监听最多让 128 个客户排队。

在 Windows 上，不管用哪种实现：

- 系统收下数据，`send` 就算完成。只要连接的缓冲区还有一点空，Windows 就会整个收下，不管多大，所以对方不读数据这件事，会比 Linux 晚一两次 `send` 才发现。
- 连接断开之后，Linux 上 `send` 报 `Os(32)` 的地方，这里可能报 `Os(104)` 或 `Os(103)`。
- 超时最多会晚一个时钟周期（约 16 毫秒，除非程序向系统要了更细的）。
- `sync` 要求文件是以可写方式打开的，否则返回 `Os(9)`。
- 一个端口只能有一个监听：第二个会被拒绝，不会和第一个并存。文件打开期间，别人仍可读、写、改名和删除它，和 Linux 一样。

**这个库不猜测死锁。** 两个互相等待的任务会一直等下去，除非你设了超时：`Io` 无法知道别的线程会不会叫醒它们。`Stuck` 只有一个意思：任务对自己所在的 `Io` 调用了 `shutdown`。

## 实际用的是哪一种

`Auto` 会用一个真实操作试一下 io_uring，内核或容器不允许就改用 epoll；在 Windows 上用 `Iocp`，在 macOS 和 iOS 上用 `Kqueue`。`io.info()` 会告诉你用的是哪种、为什么。点名要 `Uring` 而用不了时会直接失败，不会悄悄换成别的。直接调用在每种实现上都是同一段代码：一个线程只等一件事，用 io_uring 没有好处。

`Auto` 优先选 io_uring，是因为同时做很多 `direct` 读时，它的开销只有 epoll 加线程的几分之一；而服务网络连接时，持续接收配 io_uring 最省处理器。

### 测过什么

只在 Linux 上测过：内核 7.0 和 6.8 各用三台空闲的 GitHub 机器（4 个虚拟处理器），服务端用一个线程，全部走本机回环，表里是中位数。「手写」指一个 epoll 循环，所有连接共用一块缓冲区，`std/net` 就是这种做法。

回显服务器、64 字节的消息，每次回答所用的处理器时间，和手写的循环相比。客户收到回答就立刻发下一条，所以服务端的处理器一直是满的；只有最后一行是每秒共发 4 万条，是它能力的三分之一到三分之二：

| 连接数 | Linux | `recv`，`Uring` | `recv`，`Epoll` | `recv_all`，`Uring` | `recv_all`，`Epoll` |
| --- | --- | --- | --- | --- | --- |
| 100 | 7.0 | 少 5% | **多 12%** | 多 3% | **多 13%** |
| 100 | 6.8 | 少 15% | **多 10%** | **多 19%** | **多 11%** |
| 1000 | 7.0 | 少 11% | 少 11% | 少 20% | 少 10% |
| 1000 | 6.8 | 一样 | 少 17% | 少 17% | 少 19% |
| 2500 | 7.0 | 少 1% | 少 6% | 少 14% | 少 5% |
| 2500 | 6.8 | 一样 | 少 10% | 少 16% | 少 10% |
| 5000 | 7.0 | 少 3% | 少 5% | 少 16% | 少 6% |
| 5000 | 6.8 | 多 6% | 少 4% | 少 13% | 少 7% |
| 5000，没有跑满 | 7.0 | 多 8% | 多 8% | 多 3% | 一样 |
| 5000，没有跑满 | 6.8 | **多 10%** | 多 1% | 一样 | 多 4% |

以上是 C 部分的数字。同样的服务端用 Pion 写（和 `examples/echo` 一样）：

| 连接数 | Linux | `recv`，`Uring` | `recv`，`Epoll` | `recv_all`，`Uring` | `recv_all`，`Epoll` |
| --- | --- | --- | --- | --- | --- |
| 1000 | 7.0 | 少 6% | 少 7% | 少 20% | 少 3% |
| 1000 | 6.8 | 少 1% | 少 14% | 少 14% | 少 13% |
| 5000 | 7.0 | 多 2% | 少 1% | 少 14% | 一样 |
| 5000 | 6.8 | 多 2% | 少 3% | 少 9% | 少 3% |
| 5000，没有跑满 | 7.0 | **多 13%** | **多 15%** | 多 4% | **多 10%** |
| 5000，没有跑满 | 6.8 | 多 9% | **多 12%** | 多 6% | 多 6% |

各轮之间本来就差 10% 到 20%，100 个连接时差得更多，所以几个百分点的差别不说明问题。只有一个连接时，差别比这个波动还小。总的来说，连接多、处理器跑满时，`recv` 和手写的循环差不多，`recv_all` 配 `Uring` 更省；只有 100 个连接，或者处理器有空闲时，批量操作大多会多用一些。io_uring 一次读多少，内核在 6.8 和 7.0 之间改过（大约是 6.14）；这个库在改动前后的内核上做法不同，中间的版本没有测过。

5000 个客户同时不停地说话，到最后一个客户得到第一次回答为止的时间：

| | Linux | `recv`，`Uring` | `recv`，`Epoll` | `recv_all`，`Uring` | `recv_all`，`Epoll` | 手写 |
| --- | --- | --- | --- | --- | --- | --- |
| 全部连上之后，一起开始说话 | 7.0 | 0.09 秒 | 0.09 秒 | 0.07 秒 | 0.08 秒 | 0.09 秒 |
| 全部连上之后，一起开始说话 | 6.8 | 0.09 秒 | 0.09 秒 | 0.11 秒 | 0.08 秒 | 0.09 秒 |
| 1000 个正在说话，又来 4000 个；同时挂 64 个 `accept` | 7.0 | 0.12 秒 | 0.13 秒 | 0.11 秒 | 0.13 秒 | 0.17 秒 |
| 1000 个正在说话，又来 4000 个；同时挂 64 个 `accept` | 6.8 | 0.22 秒 | 0.18 秒 | 0.24 秒 | 0.17 秒 | 0.28 秒 |
| 同上，用 Pion 写 | 7.0 | 0.12 秒 | 0.13 秒 | 0.11 秒 | 0.13 秒 |  |
| 同上，用 Pion 写 | 6.8 | 0.21 秒 | 0.15 秒 | 0.18 秒 | 0.14 秒 |  |
| 同上，用 C 写，但只挂一个 `accept` | 7.0 | 1.40 秒 | 0.80 秒 |  |  |  |
| 同上，用 C 写，但只挂一个 `accept` | 6.8 | 0.79 秒 | 0.76 秒 |  |  |  |

在随机位置读 4 KB，每次所用的处理器时间，单位微秒（三台机器的范围，Linux 7.0）：

| | `pread` | `Uring` | `Epoll` |
| --- | --- | --- | --- |
| 已在内存里，一次一个 | 0.7 到 0.9 | 1.1 到 1.4 | 0.9 到 1.1 |
| 已在内存里，同时 32 个 | 1.1 | 0.8 到 0.9 | 0.9 到 1.0 |
| `direct`，一次一个 | 6 到 11 | 6 到 11 | 20 到 31 |
| `direct`，同时 32 个 | 9 到 10 | 3.5 到 4.2 | 27 到 29 |

从头到尾顺序读一个文件，io_uring 并不更快。读文件的数字都来自 C 部分，Pion 这一层还会给每个操作加上一点。

Windows 和 macOS 的速度完全没有测过，只检查过能正确工作：每次改动都会在 GitHub 的 Windows Server 2025 和 macOS 15 机器上跑整套测试，也在一台 macOS 27.3 的 Mac 上跑过。iOS 只编译过 C 部分（真机和模拟器两种目标），从来没有在真机或模拟器上运行过。

## 限制

只有 `Fibers` 才有的限制写在[上面](#fibers试验)。

- 每批的 `ops` 是 1 到 32000，每个 `Io` 的 `tasks` 是 1 到 32768。
- 整个进程最多 65535 个句柄，连接、监听、文件、任务、批和 `Io` 都算在内；有自己任务的连接占两个。用完之后，任何要打开东西的调用都返回 `Os(23)`（`busy()` 为真），新客户留在监听的队列里等，不会被接进来又立刻断开；只有当时已经挂在批里的 `accept` 接到的客户会丢。
- 目前还查不到对方的地址，也不能只关闭连接的发送方向。
- 直接调用有 `timeout_ms`；批量里的单个操作没有超时，请用 `timer` 加 `cancel`。
- 取消任务或关闭 `Io`，只能叫醒正在等这个库的调用；任务如果在等自己的 `Channel` 或 `Mutex`，叫不醒（`Fibers` 也一样）。
- `Batch` 只属于打开它的那个线程。`Io`、`Conn`、`Listener` 和 `File` 可以交给任何线程。
- 一个调用正在用某个 `Bytes` 时，不要让别的线程去改它，比如通过全局变量。常见的写法编译器会拦住，这一种拦不住。
- `Io::connect` 用系统的解析器查名字，这一步既不能取消，也不受超时限制。`Batch::connect` 只接受地址。
- 用 `direct=true`（绕过页缓存）时，位置、长度和缓冲区都要按 512 字节对齐，否则返回 `Invalid`。批量的缓冲区只要不小于 512 字节就是对齐的，不管 `buf_size` 是多少；你自己的 `Bytes` 不一定。
- 等待中的任务会占一个 `eventfd`（`Fibers` 不占；macOS 上是一个 kqueue，Windows 上是一个事件），所以每个有任务的连接要按两个描述符算。macOS 上每个监听也会多占一个。
- 如果 io_uring 本身在一批操作进行中坏了，`wait` 会先交出已经完成的，之后每次都返回那个错误：关掉这一批，另开一批。

## 测试

```sh
sh scripts/c-suite.sh aio                 # C11 测试，每种实现都跑：-O2 -Werror、ASan+UBSan、TSan
pionc test --json packages/aio            # Pion 这一层，用假实现测
pionc run packages/aio/e2e/threads        # 同一个程序，在每种实现上跑
pionc run packages/aio/e2e/least          # 几乎不用 Pion 运行时的最小程序
pionc run packages/aio/e2e/fibers         # `Fibers` 必须守住的：引用计数、锁、栈、一万个任务反复开关
pionc run packages/aio/e2e/docs           # 检查接口清单和这里的例子与代码一致
```

上面那些数字用的程序在 [`bench`](bench/README.md) 里。

设了 `PION_AIO_REQUIRE_URING=1`，内核不允许 io_uring 就算失败，不再只是提示一句。
