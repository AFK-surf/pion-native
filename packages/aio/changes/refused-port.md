| On Windows a connect failed now and then with `Os(98)`, when the machine had given out some 16,000 TCP ports within two minutes | It is made once more with a new socket, which gets another port | Nothing |
| Windows 上，两分钟内发出去的 TCP 端口到了 1.6 万个左右时，连接偶尔会以 `Os(98)` 失败 | 换一个新的套接字再连一次，它会拿到别的端口 | 不用改 |
