| On Linux with another processor than x86-64 or arm64, such as RISC-V, no program with this package could be linked: `undefined symbol: __wrap_pion_chan_new` | It links and runs. `Fibers` answers `Unsupported` there | Nothing |
| 在 Linux 上，x86-64 和 arm64 以外的处理器（比如 RISC-V）链接不出用了这个包的程序：`undefined symbol: __wrap_pion_chan_new` | 能链接，也能跑。那里 `Fibers` 返回 `Unsupported` | 不用改 |
