# aio

[English](README.md) · [完整接口清单：每个类型和函数的签名、错误、缓冲区归谁（英文）](API.md)

一套接口管网络连接、文件和并发任务，底层实现可以换，思路来自 Zig 的 `std.Io`。程序拿到一个 `Io` 就用，从不过问它底下怎么做。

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

底层用哪种实现，只在打开 `Io` 的那一行决定，程序其余部分不用改：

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
| `Fake` | 没有内核、网络和磁盘：收到什么、谁先完成，都由测试决定 |

Linux 有 `Uring` 和 `Epoll`，macOS 和 iOS 有 `Kqueue`，Windows（10 及以后）有 `Iocp`；`Threads` 和 `Single` 这几个系统都有。指定了别的系统的实现，会得到 `Unsupported`。Android 上能编译，但每次 `Io::open` 都返回 `Unsupported`；`Fake::new` 在那里会 panic 并说明原因。目前程序还不能插入自己写的实现。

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

- `group` 会等里面启动的所有任务结束。
- `async(g, f)` 可能在返回前就把 `f` 跑完，也可能让它和你同时跑。
- `concurrent(g, f)` 保证 `f` 和你同时跑，做不到就返回 `NoConcurrency`。只要 `f` 可能要等你，就用它。
- `wait(future)` 取结果；`cancel(future)` 先请任务停下，再取结果。任务会从下一个需要等待的调用得到一次 `Err(Canceled)`，然后照常返回。只有对任务自己所属的 `Io` 的调用才算。
- `e.busy()` 表示机器暂时缺什么，稍等再试。`accept` 的其他错误都表示这个监听结束了。一个客户出错，不该让整个服务停下。
- `blocking(f)` 用来包住会阻塞或很吃栈的调用（SQLite、FFmpeg），`check()` 用在长时间的计算里。现在就用上：今天它们没有代价，等任务不再是线程时程序仍然正确。

**目前每个任务就是一个线程。** `tasks~` 限制同时运行多少个，不写就是 1024。要同时服务几千个连接，请用批量操作。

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
- `examples/echo` 是一个完整的服务器，两种写法都有：`pionc run packages/aio/examples/echo -- auto batch 7000`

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
| 自己开的线程 | 没有（内核可能有） | 批量读取不在内存里的文件时，开一个线程池 | 批量里用到文件时，开一个线程池 | 批量里用到文件时，开一个线程池；`direct=true` 的读不用 | 每个等待中的操作一个 | 没有 |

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

`Auto` 优先选 io_uring，是因为同时做很多 `direct` 读时，它的开销只有 epoll 加线程的几分之一；而服务网络连接时，它并不比 epoll 更费。

### 测过什么

只在 Linux 上测过：三台空闲的 GitHub 机器（4 个虚拟处理器，AMD EPYC，Linux 7.0），服务端用一个线程，全部走本机回环，表里是中位数。「手写」指一个 epoll 循环，所有连接共用一块缓冲区，`std/net` 就是这种做法。

回显服务器、64 字节的消息，每次回答所用的处理器时间，和手写的循环相比：

| 连接数 | `Uring` | `Epoll` |
| --- | --- | --- |
| 1 | 多 10% | 多 3% |
| 100 | 差别在波动范围内 | 差别在波动范围内 |
| 5000 | **多 30%** | **多 37%** |

100 个连接时，同一种写法各轮之间就能差 30%，比不同写法之间的差别还大。几千个繁忙的连接在这里比手写更费处理器；如果程序连这一点也要省，就不该用批量操作。

5000 个客户同时不停地说话，到最后一个客户得到第一次回答为止的时间：

| | `Uring` | `Epoll` | 手写 |
| --- | --- | --- | --- |
| 全部连上之后，一起开始说话 | 0.11 秒 | 0.10 秒 | 0.10 秒 |
| 1000 个正在说话，又来 4000 个；同时挂 64 个 `accept` | 0.13 秒 | 0.14 秒 | 0.20 秒 |
| 同上，但只挂一个 `accept` | 0.88 秒 | 1.00 秒 | |

在随机位置读 4 KB，每次所用的处理器时间，单位微秒（三台机器的范围）：

| | `pread` | `Uring` | `Epoll` |
| --- | --- | --- | --- |
| 已在内存里，一次一个 | 0.7 到 0.9 | 1.1 到 1.4 | 0.9 到 1.1 |
| 已在内存里，同时 32 个 | 1.1 | 0.8 到 0.9 | 0.9 到 1.0 |
| `direct`，一次一个 | 6 到 11 | 6 到 11 | 20 到 31 |
| `direct`，同时 32 个 | 9 到 10 | 3.5 到 4.2 | 27 到 29 |

从头到尾顺序读一个文件，io_uring 并不更快。以上都是 C 部分的数字，Pion 这一层还会给每个操作加上一点。

Windows 和 macOS 的速度完全没有测过，只检查过能正确工作：每次改动都会在 GitHub 的 Windows Server 2025 和 macOS 15 机器上跑整套测试，也在一台 macOS 27.3 的 Mac 上跑过。iOS 只编译过 C 部分（真机和模拟器两种目标），从来没有在真机或模拟器上运行过。

## 限制

- 每批的 `ops` 是 1 到 32000，每个 `Io` 的 `tasks` 是 1 到 32768。
- `Batch` 只属于打开它的那个线程。`Io`、`Conn`、`Listener` 和 `File` 可以交给任何线程。
- 一个调用正在用某个 `Bytes` 时，不要让别的线程去改它，比如通过全局变量。常见的写法编译器会拦住，这一种拦不住。
- `Io::connect` 用系统的解析器查名字，这一步既不能取消，也不受超时限制。`Batch::connect` 只接受地址。
- 用 `direct=true`（绕过页缓存）时，位置、长度和缓冲区都要按 512 字节对齐，否则返回 `Invalid`。批量的缓冲区只要不小于 512 字节就是对齐的，不管 `buf_size` 是多少；你自己的 `Bytes` 不一定。
- 等待中的任务会占一个 `eventfd`（macOS 上是一个 kqueue，Windows 上是一个事件），所以每个有任务的连接要按两个描述符算。macOS 上每个监听也会多占一个。
- 如果 io_uring 本身在一批操作进行中坏了，`wait` 会先交出已经完成的，之后每次都返回那个错误：关掉这一批，另开一批。

## 测试

```sh
sh scripts/c-suite.sh aio                 # C11 测试，每种实现都跑：-O2 -Werror、ASan+UBSan、TSan
pionc test --json packages/aio            # Pion 这一层，用假实现测
pionc run packages/aio/e2e/threads        # 同一个程序，在每种实现上跑
pionc run packages/aio/e2e/docs           # 检查接口清单和这里的例子与代码一致
```

设了 `PION_AIO_REQUIRE_URING=1`，内核不允许 io_uring 就算失败，不再只是提示一句。
