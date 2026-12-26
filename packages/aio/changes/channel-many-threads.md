| With `Fibers`, once tasks of more than 62 threads had waited for a `Channel`, a value for one of them could lie there until another thread had stopped computing | It goes to that task at once, however many threads there are or were | Nothing |
| 用 `Fibers` 时，先后有过 62 条以上线程的任务等过 `Channel` 以后，给某个任务的值可能一直送不到，要等另一条线程算完 | 马上送到，不管有过多少条线程、现在有多少条 | 不用改 |
