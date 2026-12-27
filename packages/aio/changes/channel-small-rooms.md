| When several threads `send` on a `Channel` with room for only one or two values, whoever took from it and found it empty slept until one of them had been woken and had its turn | It takes the next value at once, which is 2 to 5 times as fast | Nothing |
| 几个线程都往一个只放得下一两个值的 `Channel` 里 `send` 时，来取的人发现它空着，就得睡着等，等到其中一个线程被叫醒、轮到它跑 | 马上取到下一个值，速度是原来的 2 到 5 倍 | 不用改 |
