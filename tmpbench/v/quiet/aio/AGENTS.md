# Working on `packages/aio` (for agents)

These rules come on top of those in the `AGENTS.md` at the root of the repository. Ports that Windows gives out (`bind_port`, `connect_unbound`) are the same rule for `udp`, `tcp` and `aio`: it stands in the root's `AGENTS.md`.

## aio (`packages/aio`) model

### Handles, tasks and closing

- one `Io` type with the backend as a tag inside C, never a trait or `dyn` (that is not `Send`), so nothing in Pion asks which backend runs, and every behaviour test runs on all of them (`native/pion_aio_test.c`, `e2e/threads`): a rule that only one backend keeps goes into the README's "What differs" table or is a bug.
- Handles are the packed-state ones, but with 20 bits for the slot, 42 for the generation and 20 for the pins, in one table for every kind (Io, task, batch, connection, listener, file, fake object). That table and what each batch knows of a socket (`watch_of`) grow by `CHUNK` slots and never shrink, so a slot is only reached through `slot_at`, and the C suite runs on both sides of where they grow (`pion_aio_test_skip_slots`); the last pin closes the descriptor, so `close` never waits, and sockets in use are `shutdown` first.
- `slot_new` publishes a handle under `g_table_lock` and refuses one whose `Io` is over; `shutdown` sets that `over` under the same lock, so its one sweep misses nothing.
- Direct calls are the same code everywhere: try once, else `poll` on the descriptor and the task's own `eventfd` (cancel; Windows: one overlapped operation and `WaitForMultipleObjects`). io_uring is used by batches alone, except with `Fibers`.
- The group of a call is thread-local state, which is right because the compiler lets `g` out neither to a child task nor into an inner group (`E_SCOPE_ESCAPE`); a task's result is stored before the task is `over`.
- `Future::{ .. }` of a task is made by the C side (`future`), which writes what the task returned into it before the task is over and never again: whoever reads it has waited for that (`pion_aio_task_wait`). The order of its fields in `src/aio.pion` is that of the C structure.
- `pion_aio_task_start` starts a task's thread, not Pion's `spawn`, which ends the program when the system has no thread left: C gets the address of an array that holds the closure (an `extern "C"` import takes no closure), freezes its counts as `spawn` does, and an error means that nothing ran and the task is over. The group's own thread joins its threads.
- `pion_aio_close` closes only what belongs to that `Io` (`slot.owner`); the library itself uses `close_handle`.
- A `Conn`, `Listener` or `File` closes when its last count goes: C makes the object (`pion_aio_own`) with a drop function, and Pion writes `Conn::{ .. }` only in `Fake`, whose own values close nothing, so that a test can look at what it made. The slot does not know the object: a batch gets a count of it with each operation (`pion_aio_batch_keep`), and the event takes that count along, a piece of a standing receive one of its own (`test_owned`). A handle that goes to C out of such a value needs the value alive until the call has returned (`let _ = c.h`), since Pion lets go of it at its last mention.
- An `Io` or a `Batch` never closes by itself, since that waits.
- `table_full` is asked before a client is taken, never after, so that a client for whom no handle is left stays in the listener's queue.
- A cancel is cooperative and reported once, by the next call that waits; nothing unwinds.
- `io->lock` guards tasks, groups, pool work and fakes; it is never held over a system call that may block.

### Batches

- A batch belongs to one thread and owns its buffers: a buffer goes back only after the kernel or the pool has let go of it, also after a cancel, and if waiting for that fails the memory is leaked, never freed.
- Operations of one direction on one connection form a chain and start one after the other.
- Accepts have no order: where the kernel does the work they all start at once (`chain_of`), else one client comes in a turn; finished ones have a list of their own (`came`), handed out by turns with the rest, and one that did not end at once makes the next `wait` ask the system (`test_crowd`).
- `wait` hands out at most `TURN` operations, and asks the system again once so many were handed out: whoever answers fast otherwise goes round and round among what is finished already, and with thousands of connections others wait more than a second for their first answer (`test_fair`).
- A batch has two places for each of its `ops`: that many buffers, and that many operations without one (`nplain`), so an operation with a buffer is never refused for want of room (`test_always_room`): what a standing receive brought would be lost. `ops` stays at most 32000 so that the completion ring has room for one of each.

### Standing receives

- A standing receive (`RECV_ALL`, `all`) holds no buffer while it waits. On io_uring it is a multishot receive over a ring of at most 256 buffers of the batch (`lent`), and in every other case, old kernels too, `take` reads into a free one once there is something, the next piece only after this one was handed out. Pieces are items of the list `done` (`pieces`), and the end comes behind them.
- The ring is lent buffers only while a standing receive is under way (`unlend`), and never those of a batch with a single one; a buffer comes back from it only when the kernel has no receive left that could use it (`nring`).
- With no buffer free a standing receive is parked, and nobody is told: `park` is the only way into that queue and `unpark` the only way out, for one of four reasons (a free buffer, its cancel, its connection closed, its batch closed). Whoever causes one sets no hint: `unpark` asks each one parked before `wait` sleeps or answers `FULL` (only such ones are left, and no limit), and while there is always something else to do, before as many were handed out as are parked. The order matters for a close from another thread: count in `io->nparked` first, then look at the connection; `close_handle` marks first, then looks at the count.
- `pion_aio_test_batch` checks all of this between two calls; the fake runs it over random orders (`test_fake_random`, which names the seed that failed).

### Taking turns

- Nothing is read long before its answer: Linux confirms such data at once, a packet more for each request and a third of the time with 5000 connections. So `epoll_wait` gets only as much room as the turn has left (`room_for`), io_uring is not asked while a turn's worth lies ready. Kernels before 6.14 move everything they can once asked, so where that shows (`far`) receives and accepts only wait in the ring and are done by the batch's thread when their turn comes (`poll_ended`); an accept is then tried at once (`client_now`), since a place at the end of a long ring kept new clients out for a second (`test_crowd_busy`), and there no buffers are lent, except in tests.
- After a receive the socket is looked at once, not after the hand-out, when the next request may be here (`look_behind`; on io_uring the kernel's own flags, `empty`): taking that then would also let whoever answers fast jump the queue (`test_no_jump`).
- Each of these can starve the quiet ones, so each has its bound: events that brought nothing use up no room, the kernel is asked once twice as much was handed out as it told last, at least two turns (`owed`; Linux 7.0 tells only some 20 at a time; `test_fair`), and parked ones start for a buffer only while less than `TURN` pieces lie ready (`test_standing_fair`). For the same reason one that filled its last buffer takes a piece in a turn (`single`) once the ring ran empty: the kernel gives one connection up to 32 in a row.

### What fails, and how

- A socket counts as readable until a `recv` says `EAGAIN`, or `poll` that there is nothing, never because one was short: an edge-triggered event does not come again for what arrived together with urgent data or a hang-up.
- A ring that fails, or has no place for an entry, is `broken` for good: `wait` drains what is ready and then gives that error, so nothing is dropped without a word.
- An operation that needs a thread and finds no place is refused (`NO_CONCURRENCY`), never queued: queued behind the one it should wake, it would hang for ever. For the same reason the library never declares a deadlock: `STUCK` is only a `shutdown` from a task of that very `Io`.

### Backends and the public interface

- `Auto` runs a real operation before it trusts io_uring (seccomp may allow the setup and refuse the rest), and says why it did not.
- The public interface must not name threads, stacks or schedulers, so that tasks can become fibers without a change to it. The one that does is `on_one_thread`, which only who binds a C library needs.
- Every entry point is also in `native/pion_aio_none.c`, which Android links and which answers `UNSUPPORTED`; add new ones there.

### Tests, files and headers

- Test hooks (`pion_aio_test_*`) exist only under `PION_AIO_TESTING`, and each test runs in `RUN`, which fails one that hangs.
- `write` of `pion_aio_open_file` is two bits, 1 to write and 2 to empty the file, which happens on the open descriptor, behind the check that it is a file.
- A direct file wants memory that lies on a sector: `by_pieces` copies for a direct call whose `Bytes` does not, while a length or position that does not fit stays `Invalid`.
- The C part has to compile with the kernel headers of Ubuntu 22.04 (Linux 5.15): newer flags and structures are defined there, never taken for granted.

### Documents

- `API.md` is written from the comments in `src/aio.pion` (`pionc run packages/aio/e2e/docs -- write`), never by hand: a public function that returns a `Result` says `Errors:`, one that a `Bytes` or `Buf` goes through says `Buffer:`.
- A Pion block in a README is a piece of a file that is compiled, and `README.zh.md` changes together with `README.md`; the same program checks all of that in CI. It does the same for `ffmpeg`, `ffmpeg_stream`, `ffmpeg_devices`, `audio_out` and `whisper`, and needs no FFmpeg for it: one program for all, never a copy. There, comments need no `Errors:`. Their blocks stand in `e2e/docs` of each package, which the Linux job checks: change a block there and in both READMEs. A new value of `FfmpegError` needs a row in its table of errors. `src/options.pion` of that program holds `OPTIONS.md` of `ffmpeg` against `e2e/options` there.

## aio `Fibers`, an experiment (`packages/aio/native/pion_aio_fiber.h`, `pion_aio_waits.h`)

- Linux and macOS on x86-64 and arm64; both are parts of `pion_aio.c`, included once. What asks the kernel is in `pion_aio_fiber_uring.h` and `pion_aio_fiber_kqueue.h`, with the same functions in both: everything else is one code, and so are the tests.
- A task is a stack, and with one core it never leaves its thread, so that Pion's counts, `#thread_local` and what C libraries keep for a thread stay right without anybody knowing of tasks. A scheduler (`sched`) and its ring belong to one thread, need no lock, and only `posted`, `told` and the `wake_fd` are for others.
- More than one core (`pion_aio_cores.h`, whose first lines say how): what has not begun goes to another thread, the closure is frozen when it is started since nobody knows yet where it runs, and with one core nothing of it is there (`group.at` is NULL).
- One that has begun may go on elsewhere too (`pion_aio_move.h`, whose first lines say when), but only out of a wait that sets `roams`: `fiber_recv`, `fiber_send` and `fiber_nap`, which only the kernel ends, and `fiber_wait` (a `Channel`, a lock), which only another task or a cancel ends. A compiler may keep the address of a thread's own things, `errno` too, from one side of a wait to the other: so all of those, and what calls them, touch nothing of the kind behind the wait but through a function that is `AWAY` (nothing inline, which becomes a part of its caller), and whoever makes another wait `roams` has to see to the same. `fiber_once` ends in `fiber_done` for that.
- Whoever wakes a task of another thread takes it along (`fiber_pull`), if both only do little between their waits (`quick`) and there are hardly more here than there. That needs the woken one off its stack (`loose`), so a thread with nothing to do sleeps on its `idler` when the last one that stopped may be taken. Whether it is taken, canceled or woken where it is, is decided under the `mu` of its thread. One whose task is over (`of` is NULL while it lets go of its closure, which may wait) stays: nothing tells where else it might go on (`test_cores_let_go`). `since` is when it was last told of something by another thread: a wait that does not write it down makes a task that computes look quick (`test_cores_apart`), and one that gathers all around itself fails `test_cores_apart` and `test_cores_spread`.
- What a task has as if it were a thread goes along: a `tid` of its stack for its counts, on one thread at a time, and its `#thread_local` values (`own_get`). Pion's runtime ends the program when a task with a `tid` of its own touches what is the thread's. A runtime without `pion_rc_set_tid` gets the weak ones in `pion_aio_fiber.h`, and nothing moves.
- What binds a task to its thread counts in `stays`, for each time that it is taken and let go of: a `Mutex` (`mutex_claim`), a batch, `pion_aio_stay`. New things of that kind have to do the same.
- Who gives how many away is told by how long a round takes (`lap`), never by the time a thread uses alone: thirty clients that answer fast fill a core as well as three thousand do. A thread with seats in several `Io`s tries them in turns (`sched_even`): one that has nothing to do is always the best, and when no task here is its own, nothing would ever go (`test_cores_two_even`).
- `io->lock` comes before a seat's `mu`, which is a leaf.
- A task may run only on a hired thread or on the guest that waits for it in the end (`may_run`), and `f->on` is set before the task looks whether it was canceled.
- A task is a `fiber`, small and from `malloc`; its `stack` it has from its first step to its last. One that is over hands it to the next one that begins, without a switch (`fiber_next(s, 1)` comes back as that one), so nothing that a compiler could keep across that call may depend on the task or the thread: `fiber_once` and `fiber_landed` are `JUMP` for that (GCC on arm64 at `-O3` crashed).
- Idle stacks stay warm, never given back one by one with `madvise`: a thread keeps `FIBER_WARM` and gives back, a few at a time, what nobody needed for `TIDY_AFTER` (`stacks_tidy`, whenever it asks the ring); what a thread leaves behind (`g_stacks`) `stall_watch` gives back. Memory must not only grow (`test_fiber_stacks`).
- No memory for a stack is no error of a task that was started already: it waits (`starved`) for a stack that another one leaves, or for the system, and tries again each `STARVED`. A new one is refused when its thread has none that is idle. So that nobody waits for a stack while another thread sleeps on one: whoever is the first to lack one tells all threads (`stacks_lack`), each lets go of its idle ones before it sleeps (`stacks_share`), and a thread whose task is over sleeps on a stack of its own (`idler`), never on that of the task (`test_fiber_no_stack`, `test_cores_no_stack`).
- A task that never waits must cost next to nothing, so what only a wait needs begins with its first one (`fiber_waits`: from there on it is in `here`, where a cancel from another thread looks for it), and before the ring is asked, which may tell of that cancel (`test_soft`). What only other threads need of a thread, the lock of `here` and a locked `busy`, is left out while it has no `seats`.
- Whoever starts tasks lets them go first once `AHEAD` of them have not begun: else ten thousand short ones are all there at once, and most of the time goes into memory that is touched for the first time.
- Whoever puts a wake on another thread's list still uses that thread's `wake_fd` afterwards, when the woken one may be over already: `posting` keeps the scheduler until then.
- A task is over in `task_over`, which makes room for the next one, but its group and `shutdown` wait for `task_gone`, behind the last use of its closure: on another thread they would else return while what it held is still open (`test_fiber_let_go`).
- A thread may have a seat in several `Io`s, and `sched_idle` looks at each of them every time: `watched` of one, left with a thread that looks only at another, leaves that one without help for good (`test_cores_two_looks`).
- Whoever starts a task counts it and then asks whether somebody looks; whoever stops looking, for whatever reason, says so and then asks at once whether anything is left (`sched_idle`, `sched_busy`). `LOOK_ANYWAY` is a backstop that nothing may need: `pion_aio_test_missed` has to be 0 after the whole suite.
- Before you change who looks, wakes or hires (`fresh_add`, `sched_idle`, `sched_busy`, `seat_look`, `seat_call`, `seat_hire`), change `native/pion_aio_cores_model.py` the same way and run it: it goes through every order, and has to find each fix that it takes back.
- `brief` is the `Io`'s, not a thread's: a task given away tells its starter too, or a hundred that take a microsecond all travel.
- A task that its starter waits for at once (`waits`, from `io.all` of one) calls no other thread.
- A wake from elsewhere goes through `fiber_wake`, once for each park; whoever leaves a wait takes back what was posted for it (`park_off`), or the next wait would end for no reason.
- Whatever may go round without waiting calls `fiber_turn`, and the ring is looked at every `TURN` switches, unless a turn's worth can go on already (`has_enough`, bounded by `owed` as with a batch), so that nobody starves. What the kernel told of and did not fit in a turn does not count as that (`sched_look`): one task that never stops kept it out for good (`test_fiber_looked_for`).
- To look is not to ask: with nothing to hand over and no sleep ahead the kernel is only entered when it shows that it has something to tell (`ring_quiet`), or two tasks that talk to each other pay for a system call each 32 switches (`test_fiber_quiet`). Both signs count, `IORING_SQ_TASKRUN` and `IORING_SQ_CQ_OVERFLOW`, and only where the kernel promised them (`shown`, Linux 6.1; without it every look asks). Not asked, `owed` and `far` stay as they are, and the times that passed are looked at all the same.
- Whatever counts on a thread that enters the kernel now and then has to say so, since one whose tasks only talk to each other may not do it for milliseconds. What comes for the ring of a batch is such a thing: it shows nowhere, so while a task waits for one every look asks (`batches`; `test_fiber_looked_for`).
- `fiber_op` and `fiber_sleep` never ask the ring before the task has stopped, or they would hear there of a wake or a cancel that is meant for the wait they are about to begin. On macOS `fiber_poll` may have to (no room for its changes), so it looks for a cancel afterwards (`asked`).
- Until when a task waits is the thread's own affair (`pion_aio_fiber_timers.h`: `timers`, a pairing heap inside the fibers, so that a wait never fails for want of memory). The kernel is only told how long the thread may sleep: a limit of its own for each operation made a wait take 3.0 µs instead of 1.8. What passed is seen each time the ring is asked, and then only as many go on as it left of the turn, at least half a one (`timer_turn`): all at once they stay in step from then on, and what is new waits each time behind the last of them (`test_fiber_fair_times`); with a quarter they did not keep up once there were 8192 connections, and what is read long before its answer costs a packet more. Whoever is later than `LATE` goes on in any case, since with others that always can go on the ring is asked seldom (`test_fiber_fair_late`). With one at a time a thread with several cores would never have any to give to another one: all that began there would stay (`test_cores_crowd`). A task leaves the heap before it is `fiber_ready`, never later by itself, since what is ready may go to another thread; `lim.until` is 0 then.
- A receive never looks at once (`POLL_FIRST`): whoever answers fast would go round in front of the rest, and data read long before its answer costs a packet more; where the kernel tells of everything at once (`far`) the ring only waits and the task reads when its turn comes (`test_fiber_fair`).
- Files through the page cache go without the ring where that does not wait (`file_at_once`).
- New code that may block has to ask `t_sched` first: a system call that sleeps stops every task of the thread.
- What Pion itself waits with comes here by `--wrap` in `pion.toml`: the names there, the lists `WAITS` and `CHANNELS` and those of the tests are one list, to be checked against `pion_rt.h` whenever the toolchain is raised.
- A `__real_` name is weak and brings nothing into the program, so only functions of the runtime's `pion_rt.o` may be asked that way (`e2e/least`).
- The wrappers of a `Mutex` and a `scope` ask the real function only for what it can answer at once, look again after they are on the list (`park_on`), and pass a wake on that they did not use.
- Nothing may walk past those that wait for the same: each lies on a stack of its own, so a thousand of them took 0.2 ms for each message of a `Channel`. All that wait for one thing are a ring (`ring_at`; in a `Channel` those of one party, `party_in`), and `test_fiber_crowd` and `test_chan_many` count who was gone past.
- Of the tasks that wait for a client of one listener only one asks the system (`asked`, `turn_wait`): it would wake all of them for each client. Whoever leaves with the turn hands it on, whatever became of it (`turn_over`; `test_fiber_door`).
- A client is taken without a turn for the others, but only `AHEAD` in a row (`fiber_door`; `test_fiber_door_busy`). With a turn before each one a crowd at the door comes in ever more slowly, since a round of all that are in gets longer with each of them: of 16384 that came at once the last 2500 waited for their first answer 0.3 to 1.2 s.
- A task knows the groups it has open (`open`, `outer`), so a cancel never looks through those of others (`test_fiber_nested_cancel`).
- The runtime knows a `Mutex`'s owner by its thread, so who has one is written down before it is asked (`mutex_claim`), by every thread while an `Io` with `Fibers` is open (`g_fiber_ios`).
- `t->fib` is cleared under `io->lock` before a group's fibers go, since a cancel from another thread may come late.
- A ring that is waited for inside another one must not have DEFER_TASKRUN (`WATCHED` in `ring_open`; `test_fiber_batches`).
- `fiber_jump` tells the compiler that every register is lost, and is `noipa`: GCC otherwise keeps a value in a register that the list leaves out (`x18` on arm64), which only an optimized build shows. A new architecture needs that list complete, and a run of the C suite on it at `-O2` and `-O3`.
- A sanitizer has to hear of every stack (`fiber_new`, `fiber_go`, `fiber_free`), since a stack is dropped in the middle of its calls: each one that ThreadSanitizer takes for a piece of the thread's own leaves four of them on its list, which has 65536 places and no check, and what crashes then is anything. `pion_aio_sanitize.h` alone says which one is there, by GCC's macros and in Clang's way. The C suite says which one it asked for (`PION_AIO_BUILT_*`), so that a compiler that is not understood does not compile, and `test_fiber_told` asks the tools themselves.
- What came with Linux 5.19 is asked for only where `tells` is set; `test_fibers_old` runs on a ring that refuses it, as 5.15 does.
- What blocks and is not ours goes to `fiber_aside`, on a thread with the stack every other one has (`io.blocking`, names): the closure is frozen before, since its counts are then touched on two threads. Those threads are kept (`pion_aio_hands.h`), but no call ever waits for one: it takes one that rests or begins a new one, since a call may wait for another call. Only how many rest is bounded, and for how long. One rests before its task goes on, so that the `shutdown` behind that finds it, and one that does not rest is joined by the task (`test_fiber_hands`).
- `e2e/fibers` holds what must stay true for Pion programs.

### `Fibers` on macOS

- A kqueue only says that something can be done: a task waits there and then does it itself, as on Linux where `far` is set. All waits are EV_ONESHOT and one for each descriptor and direction, whoever and however many wait (`fd_on`). A wait that ended early is not taken back from the kernel: what comes for it finds nobody.
- The linker there has no `--wrap`. With `-interposable` each call from one file to another goes through a place that holds the address, and `waits_lead` changes those before `main`. `pion_aio_waits_mark` tells whether the flag was there: without it `Fibers` is `Unsupported`, and so it is with places that are filled in only at the first call (`__la_symbol_ptr`, in a program for a macOS before 12): what they hold until then tells nothing. `-bind_at_load` avoids them, but the linker warns about it for every newer macOS, so `pion.toml` leaves it to the program. The real functions are reached through `volatile` pointers alone: a compiler that knows what they hold calls by name, and so leads back into the wrapper for ever, which only an optimized build shows. The C suite has neither (its own runtime has both names), so only the programs in `e2e` try this.
- The guard below a stack gives SIGBUS. `sigaction` says SA_SIGINFO there for a signal that nobody handles.
- Whether a file was waited for is told by how little of its own time the thread used (`file_at_once`), never by the time that passed beside it: a machine with too much to do takes a thread's turn away for longer than a disk takes, and the CI's does.
- A call on a file goes to the pool of the `Io` (`fiber_pool`), whose threads are few: never something that may wait for another task.

## aio names, addresses, datagrams (`packages/aio/native/pion_aio_path.h`, `pion_aio_udp.h`)

- parts of `pion_aio.c`, included once; tests in `pion_aio_names_test.h`, which run on every backend.
- No call on a name can be broken off, so a cancel counts only before it (`path_start`, `lookup`); in a task of `Fibers` the ring does it, and what the ring has no operation for (or the kernel answers `-EINVAL` to) goes to `fiber_aside`.
- An address crosses to Pion as four numbers, an IPv4 one always as the mapped one, so that `==` holds whichever kind of socket it came from.
- A datagram may get lost, on macOS on loopback too: tests send again and never count.
- `io.take` and `io.put` wait on a `Channel`: `pion_aio_doze` tells a cancel and gives how long the next wait may last, and on Linux and macOS the channel ends that wait, and no other, when the cancel comes (`t_soft`). The ordinary `recv` and `send` stay deaf to it: nobody there expects to be told.

## aio's `Channel` (`packages/aio/native/pion_aio_chan.h`), Linux and macOS

- A `Channel` is this library's from its first moment to its last, also between threads and without `Fibers`: every `pion_chan_*` that the compiler calls stands in `CHANNELS`, and one that the runtime made is refused (`known`). What a call answers is what `pion_rt.c` answers. iOS, Windows and Android have the runtime's.
- Whoever brings what somebody waits for does it all for that one, the value included, and then calls `wake`, the only way to wake one that waits. `got` is written last: from then on the woken one may be gone, with its stack, so nothing of it is touched behind that, and only an address goes to the kernel (`test_chan_stack_gone`).
- Of each party (the tasks of one thread, or all plain threads) one is on its way at a time, and what comes meanwhile stays in the channel. So whoever was woken calls `arrive`, whatever became of its wait: without it values lie there and everybody sleeps (`test_chan_passed_on`, `test_chan_called_in_turn`). One that leaves without having been woken takes what was left (`test_chan_in_time`).
- A task that leaves its wait takes back what was posted for it (`sched_posted`), or its next wake puts it behind itself in a list without an end (`test_chan_between_again`).
- The thread whose tasks use a channel first needs no lock for it (`enter`), until another thread comes, which takes that away for good (`own_sort`, `membarrier`; `test_chan_breaks`, which has to be red without that call, on arm64 too). Whatever looks into a channel goes through `enter` and `leave_it`, and calls nothing that may switch tasks in between.
- `soft_begin` counts the calls of a task that never has to wait, so that others get their turn. One that is woken on its own thread goes in front of all that can go on (`fiber_first`), at most `IN_A_ROW` of them for each turn that somebody has from the queue: a turn, not a wake, or one that wakes two keeps all others out for ever (`test_chan_stands_by`). Nothing else may put a task in front.
- The bell of a wake rings once the lock is free (`unlock_and_ring`): one system call. Of several in one go (a close, a drain) only the last one's does.
- A task on a thread of its own has something to be woken with before it is asked whether it was canceled (`soft_begin`): what comes later finds that, and nobody looks any more before it sleeps (`test_soft`).

## aio on Windows (`packages/aio/native/pion_aio_iocp.h`)

- a part of `pion_aio.c`, included once; `pion_aio_win.h` holds the headers, locks and error numbers, which are Linux's (the C runtime of Windows has others).
- A socket belongs to one completion port for good, so the port is the `Io`'s, not a batch's: of the threads that wait, one looks at the port (`io->leader`) and tells the others what ended for their batches, and whoever leaves wakes a successor.
- Whatever may end a wait goes through `wake_batch` under `io->lock` (a packet for the leader, a condition for the rest).
- An operation that `flying` marks ends by its own packet alone: `CancelIoEx` only asks for that. One that ended at once sends no packet (`FILE_SKIP_COMPLETION_PORT_ON_SUCCESS`), unless a socket provider in between makes that unsafe (`g_net.at_once`).
- A direct call sets the lowest bit of its event, which keeps its operation off the port, and never returns before that ended (`single_end`): a result that beats the cancel or the limit counts, and the cancel is then told by the next call.
- `close` cancels what was there; whoever starts something looks at `is_closing` after that, not only before.
- Canceling one receive makes Windows abort every other one that waits on that socket (wine does not), so an operation that ends as aborted though nobody asked starts again (`AGAIN`, `port_ended`; `test_gives_up`).
- Reads with `direct` go to the port; everything else on files goes to the pool, since Windows may block in the call that starts it.
- Never `SO_REUSEADDR` there (it lets two listen on one port).
- wine runs the suite and the e2e well enough to work on it; the word that counts is the Windows CI job's.
- The test counts every handle of the process, so it uses no lock or thread of winpthreads (each lock opens an event at the first contention and never closes it), and leaves out what comes from `CreateEventA`, which is libgcc's, and what WS2_32.dll makes for itself (`leave_out_ws2`): the lock inside `closesocket` makes one event for the whole program the first time a thread waits there, and keeps it. So the library itself must call `CreateEventW` alone, and never `WSACreateEvent`.

## aio on macOS and iOS

- the epoll part of `pion_aio.c` with a kqueue in its place (`set_*`), since both only say that trying is worth it.
- `pion_aio_mac.h` comes behind every other header: from there on `errno` is only read, and in Linux's numbers.
- What the system does otherwise, each seen on macOS 27: `shutdown` wakes nobody who waits on a listener, so a listener has a `bell`, a kqueue with one user event that `close` rings and nobody drains; `send` does not heed `MSG_DONTWAIT`, so sockets stay non-blocking; a client inherits that, `TCP_NODELAY` and `SO_NOSIGPIPE` from its listener, and must, because no option can be set any more once the peer has reset it.
- A kqueue can be polled and put into another one, so a user event takes the place of `eventfd` everywhere; a batch's own kqueue carries its wake.
