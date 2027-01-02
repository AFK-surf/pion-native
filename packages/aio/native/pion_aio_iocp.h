/* Windows' part of pion_aio.c, which includes it once, behind the Io, tasks and the types of a batch.
 *
 * Every socket belongs to the one completion port of its Io for good, whichever batch or call uses it. An operation
 * that was started ends by its own completion alone: a cancel only asks for that, and until then the kernel may write
 * into the buffer. A socket or file handle has 32 significant bits, so it fits where a descriptor does. */
static SOCKET sock_of(int fd) { return (SOCKET)(uint32_t)fd; }
static HANDLE file_of(int fd) { return (HANDLE)(intptr_t)fd; }
#define SOCK(fd) sock_of(fd)
static void sock_close(int fd) { closesocket(sock_of(fd)); }
#ifndef FIBERS
static void socket_end(slot *s) { sock_close(s->fd); }
#endif
static void file_close(int fd) { CloseHandle(file_of(fd)); }

/* As a negative errno. What has none keeps its own number, out of the way. */
static int32_t win_error(DWORD e) {
  static const struct { uint16_t win, os; } t[] = {
      {ERROR_FILE_NOT_FOUND, ENOENT}, {ERROR_PATH_NOT_FOUND, ENOENT}, {ERROR_INVALID_NAME, ENOENT}, {ERROR_BAD_NETPATH, ENOENT},
      {ERROR_BAD_PATHNAME, ENOENT}, {ERROR_NOT_READY, ENXIO}, {ERROR_TOO_MANY_OPEN_FILES, EMFILE}, {ERROR_ACCESS_DENIED, EACCES},
      {ERROR_SHARING_VIOLATION, EBUSY}, {ERROR_LOCK_VIOLATION, EBUSY}, {ERROR_INVALID_HANDLE, EBADF},
      {ERROR_NOT_ENOUGH_MEMORY, ENOMEM}, {ERROR_OUTOFMEMORY, ENOMEM}, {ERROR_COMMITMENT_LIMIT, ENOMEM},
      {ERROR_NO_SYSTEM_RESOURCES, ENOBUFS}, {ERROR_NOT_ENOUGH_QUOTA, ENOBUFS}, {ERROR_WORKING_SET_QUOTA, ENOBUFS},
      {ERROR_INVALID_PARAMETER, EINVAL}, {ERROR_WRITE_PROTECT, EROFS}, {ERROR_DISK_FULL, ENOSPC}, {ERROR_HANDLE_DISK_FULL, ENOSPC},
      {ERROR_FILENAME_EXCED_RANGE, ENAMETOOLONG}, {ERROR_FILE_TOO_LARGE, EFBIG}, {ERROR_CRC, EIO}, {ERROR_IO_DEVICE, EIO},
      {ERROR_OPERATION_ABORTED, ECANCELED}, {ERROR_NETNAME_DELETED, ECONNRESET}, {ERROR_CONNECTION_REFUSED, ECONNREFUSED},
      {ERROR_CONNECTION_ABORTED, ECONNABORTED}, {ERROR_SEM_TIMEOUT, ETIMEDOUT}, {ERROR_NETWORK_UNREACHABLE, ENETUNREACH},
      {ERROR_HOST_UNREACHABLE, EHOSTUNREACH}, {ERROR_PORT_UNREACHABLE, ECONNREFUSED}, {ERROR_BROKEN_PIPE, EPIPE},
      {WSAEACCES, EACCES}, {WSAEFAULT, EFAULT}, {WSAEINVAL, EINVAL}, {WSAEMFILE, EMFILE}, {WSAEWOULDBLOCK, EAGAIN},
      {WSAEADDRINUSE, EADDRINUSE}, {WSAEADDRNOTAVAIL, EADDRNOTAVAIL}, {WSAEAFNOSUPPORT, EAFNOSUPPORT}, {WSAENETDOWN, ENETDOWN},
      {WSAENETUNREACH, ENETUNREACH}, {WSAENETRESET, ECONNRESET}, {WSAECONNABORTED, ECONNABORTED}, {WSAECONNRESET, ECONNRESET},
      {WSAENOBUFS, ENOBUFS}, {WSAESHUTDOWN, EPIPE}, {WSAETIMEDOUT, ETIMEDOUT}, {WSAECONNREFUSED, ECONNREFUSED},
      {WSAEHOSTDOWN, EHOSTUNREACH}, {WSAEHOSTUNREACH, EHOSTUNREACH}, {WSA_NOT_ENOUGH_MEMORY, ENOMEM}, {WSAEDISCON, ECONNRESET},
      {WSAENOTCONN, ENOTCONN}, {ERROR_ALREADY_EXISTS, EEXIST}, {ERROR_FILE_EXISTS, EEXIST}, {ERROR_DIR_NOT_EMPTY, ENOTEMPTY},
      {ERROR_DIRECTORY, ENOTDIR}, {ERROR_NOT_SAME_DEVICE, EXDEV}, {WSAEMSGSIZE, EMSGSIZE}, {ERROR_MORE_DATA, EMSGSIZE},
  };
  for (size_t i = 0; i < sizeof t / sizeof *t; i++)
    if (t[i].win == e) return -t[i].os;
  return e > 0 && e < 100000 ? -(int32_t)(20000 + e) : -EIO;
}
static int32_t last_error(void) { return win_error(GetLastError()); } /* WSAGetLastError is the same one */

/* ---- Once in a process ---- */
static struct {
  LPFN_ACCEPTEX accept[2];
  LPFN_CONNECTEX connect[2]; /* [1]: of IPv6 */
  int at_once;               /* an operation that ends at once needs no packet: only without other providers in between */
  int32_t error;
} g_net;
static int net_function(SOCKET s, GUID id, void *out, DWORD size) {
  DWORD n;
  return WSAIoctl(s, SIO_GET_EXTENSION_FUNCTION_POINTER, &id, sizeof id, out, size, &n, NULL, NULL);
}
static BOOL CALLBACK net_start(PINIT_ONCE once, void *arg, void **out) {
  (void)once, (void)arg, (void)out;
  WSADATA d;
  int e = WSAStartup(MAKEWORD(2, 2), &d);
  if (e) { g_net.error = win_error((DWORD)e); return TRUE; }
  g_net.at_once = 1;
  for (int six = 0; six < 2; six++) {
    SOCKET s = WSASocketW(six ? AF_INET6 : AF_INET, SOCK_STREAM, 0, NULL, 0, WSA_FLAG_OVERLAPPED | WSA_FLAG_NO_HANDLE_INHERIT);
    if (s == INVALID_SOCKET && six) return TRUE; /* no IPv6 here, so nothing will ask for its functions */
    if (s == INVALID_SOCKET || net_function(s, (GUID)WSAID_ACCEPTEX, &g_net.accept[six], sizeof g_net.accept[six]) ||
        net_function(s, (GUID)WSAID_CONNECTEX, &g_net.connect[six], sizeof g_net.connect[six]))
      g_net.error = last_error();
    WSAPROTOCOL_INFOW p;
    int n = sizeof p;
    if (getsockopt(s, SOL_SOCKET, SO_PROTOCOL_INFOW, (char *)&p, &n) || !(p.dwServiceFlags1 & XP1_IFS_HANDLES)) g_net.at_once = 0;
    if (s != INVALID_SOCKET) closesocket(s);
  }
  return TRUE;
}
/* Before anything of Winsock, the resolver too. */
static int32_t net_init(void) {
  static INIT_ONCE once = INIT_ONCE_STATIC_INIT;
  InitOnceExecuteOnce(&once, net_start, NULL, NULL);
  return g_net.error;
}

/* Whole milliseconds, never too few: whoever waits looks at the clock again. */
static DWORD ms_until(int64_t deadline) {
  int64_t left = deadline == 0 ? 0 : deadline - now_ns();
  return deadline == FOREVER || left > INT64_C(1000000000000) ? 1000000 : left <= 0 ? 0 : (DWORD)((left + 999999) / 1000000);
}

/* ---- Direct calls ---- */
static int wake_new(void) {
  HANDLE e = CreateEventW(NULL, TRUE, FALSE, NULL);
  return e ? (int)(intptr_t)e : last_error();
}
static int wake_fd_of(task *t) {
  int fd = atomic_load(&t->wake_fd);
  if (fd < 0 && (fd = wake_new()) >= 0) atomic_store(&t->wake_fd, fd); /* a cancel before this is seen by the check after it */
  return fd;
}
/* Nothing but time, a cancel or the end of the Io ends this. */
static int32_t rest(io_t *io, task *t, int64_t deadline) {
#ifdef FIBERS
  if (t_sched && deadline) return fiber_wait_fd(-1, 0, NULL, io, t, deadline);
#endif
  int fd = t ? wake_fd_of(t) : -1;
  if (t && fd < 0) return fd;
  for (;;) {
    if (take_cancel(t)) return CANCELED;
    if (atomic_load(&io->closing)) return CLOSED;
    DWORD ms = ms_until(deadline);
    if (!ms) return TIMED_OUT;
    if (!t) Sleep(ms);
    else if (WaitForSingleObject(file_of(fd), ms) == WAIT_OBJECT_0) ResetEvent(file_of(fd));
  }
}

/* When one receive on a socket is canceled, Windows aborts all the others that wait there. Whoever asked for nothing
 * starts again. */
#define ANEW (-6002)

/* One overlapped operation of a direct call. The lowest bit of its event keeps it out of the completion port. */
typedef struct { OVERLAPPED ov; HANDLE ended; } single;
static int32_t single_new(single *o, int64_t at) {
  memset(o, 0, sizeof *o);
  o->ended = CreateEventW(NULL, TRUE, FALSE, NULL);
  if (!o->ended) return last_error();
  o->ov.hEvent = (HANDLE)((ULONG_PTR)o->ended | 1);
  o->ov.Offset = (DWORD)at;
  o->ov.OffsetHigh = (DWORD)((uint64_t)at >> 32);
  return 0;
}
/* Of an operation that has ended: 0 and how many bytes, or why not. The end of a file is no error. */
static DWORD result_of(int net, HANDLE h, OVERLAPPED *ov, DWORD *n) {
  DWORD flags, e = 0;
  *n = 0;
  if (net ? !WSAGetOverlappedResult((SOCKET)h, ov, n, FALSE, &flags) : !GetOverlappedResult(h, ov, n, FALSE)) e = GetLastError();
  return e == ERROR_HANDLE_EOF ? 0 : e;
}
/* The end of one that was started with `ok`: how many bytes it moved, or an error. It never returns before the kernel
 * has let go. A cancel or a time limit that comes too late gives way to the result, and the cancel is told next time.
 * Nothing but its own end ends one on a file. */
static int32_t single_end(single *o, int ok, slot *s, task *t, int64_t deadline) {
  int net = atomic_load(&s->kind) != K_FILE;
  HANDLE h = net ? (HANDLE)sock_of(s->fd) : file_of(s->fd);
  DWORD e = ok ? 0 : GetLastError(), n = 0;
  int32_t why = 0;
  int waited = e == ERROR_IO_PENDING;
  if (waited) {
    int fd = net && t ? wake_fd_of(t) : -1;
    HANDLE on[2] = {o->ended, file_of(fd)};
    if (net && t && fd < 0) why = fd;
    while (net && !why && !HasOverlappedIoCompleted(&o->ov)) {
      if (take_cancel(t)) { why = CANCELED; break; }
      if (is_closing(s)) { why = CLOSED; break; }
      DWORD ms = ms_until(deadline), w = ms ? WaitForMultipleObjects(t ? 2 : 1, on, FALSE, ms) : WAIT_TIMEOUT;
      if (!ms) why = TIMED_OUT;
      else if (w == WAIT_OBJECT_0 + 1) ResetEvent(on[1]);
      else if (w == WAIT_FAILED) why = last_error();
    }
    if (why) CancelIoEx(h, &o->ov);
    while (!HasOverlappedIoCompleted(&o->ov))
      if (WaitForSingleObject(o->ended, 1000) == WAIT_FAILED) Sleep(1);
    e = 0;
  }
  if (!e) e = result_of(net, h, &o->ov, &n);
  else if (e == ERROR_HANDLE_EOF) e = 0;
  CloseHandle(o->ended);
  if (!e && why == CANCELED) {
    int32_t told = 2;
    atomic_compare_exchange_strong(&t->cancel, &told, 1);
  }
  if (!e) return (int32_t)n;
  if (why) return why;
  if (net && is_closing(s)) return CLOSED;
  return net && waited && e == ERROR_OPERATION_ABORTED ? (n ? (int32_t)n : ANEW) : win_error(e);
}

/* Errors of an accept that belong to one client, not to the listener. ENOTCONN: it left before `accepted`. */
static int client_gone(int32_t e) {
  return e == -ECONNRESET || e == -ECONNABORTED || e == -ENOTCONN || e == -ENETUNREACH || e == -EHOSTUNREACH;
}

/* Every socket is made here or goes through here: overlapped, not blocking, on the port of its Io. */
static int32_t sock_setup(io_t *io, SOCKET s) {
  u_long on = 1;
  BOOL yes = TRUE;
  if (ioctlsocket(s, FIONBIO, &on) || setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (char *)&yes, sizeof yes)) return last_error();
  if (!io->port) return 0;
  if (!CreateIoCompletionPort((HANDLE)s, io->port, 0, 0)) return last_error();
  if (g_net.at_once &&
      !SetFileCompletionNotificationModes((HANDLE)s, FILE_SKIP_COMPLETION_PORT_ON_SUCCESS | FILE_SKIP_SET_EVENT_ON_HANDLE))
    return last_error();
  return 0;
}
static int sock_new(io_t *io, int family) {
  SOCKET s = WSASocketW(family, SOCK_STREAM, IPPROTO_TCP, NULL, 0, WSA_FLAG_OVERLAPPED | WSA_FLAG_NO_HANDLE_INHERIT);
  if (s == INVALID_SOCKET) return last_error();
  int32_t e = sock_setup(io, s);
  if (e) closesocket(s);
  return e ? e : (int)s;
}
/* Windows gives out the ports for port 0 from one counter, never 65535. When 65534 is taken as the counter comes to
 * it, `bind` fails with WSAENOBUFS, however many ports are free. That call has moved the counter back to the first port,
 * so the same call made once more gets one. When ports or memory did run out, it fails again, and that error stands. */
static int bind_port(SOCKET s, const struct sockaddr *a, int len) {
  int rc = bind(s, a, len);
  if (rc && WSAGetLastError() == WSAENOBUFS && !((const struct sockaddr_in *)(const void *)a)->sin_port) rc = bind(s, a, len);
  return rc;
}
/* ConnectEx wants a bound socket. On this machine nobody has to be asked again: without this, Windows takes two
 * seconds to say that nobody listens. */
static int32_t connect_ready(int fd, const struct sockaddr_storage *to) {
  struct sockaddr_storage any = {.ss_family = to->ss_family};
  int six = to->ss_family == AF_INET6;
  if (six ? IN6_IS_ADDR_LOOPBACK(&((const struct sockaddr_in6 *)to)->sin6_addr)
          : (ntohl(((const struct sockaddr_in *)to)->sin_addr.s_addr) >> 24) == 127) {
    struct { uint16_t rtt; uint8_t again; } fast = {0xffff, 0xfe}; /* TCP_INITIAL_RTO_PARAMETERS: only one SYN */
    DWORD n;
    WSAIoctl(sock_of(fd), _WSAIOW(IOC_VENDOR, 17), &fast, sizeof fast, NULL, 0, &n, NULL, NULL);
  }
  return bind_port(sock_of(fd), (struct sockaddr *)&any, six ? sizeof(struct sockaddr_in6) : sizeof(struct sockaddr_in)) ? last_error() : 0;
}
/* Whether a connect failed only for the port that Windows had chosen, so that a new socket connects. It comes when no
 * socket has 65534 but a connection that ended less than two minutes ago (TIME_WAIT): Windows begins anew by itself then,
 * and gives the first port even if another such connection has that one, which it never does elsewhere. If that one went
 * to the same address, the connect fails, and it would each time: the socket keeps its port. */
static int is_port_refused(int32_t e) {
#ifdef PION_AIO_TESTING
  if (e == -EADDRINUSE) atomic_fetch_add(&g_ports_refused, 1);
#endif
  return e == -EADDRINUSE;
}
/* What ConnectEx and AcceptEx leave undone. */
static int32_t connected(int fd) { return setsockopt(sock_of(fd), SOL_SOCKET, SO_UPDATE_CONNECT_CONTEXT, NULL, 0) ? last_error() : 0; }
static int32_t accepted(int fd, int listener) {
  int32_t lie = client_came();
  SOCKET l = sock_of(listener);
  if (lie) return lie;
  return setsockopt(sock_of(fd), SOL_SOCKET, SO_UPDATE_ACCEPT_CONTEXT, (char *)&l, sizeof l) ? last_error() : 0;
}
#define ACCEPT_ROOM (sizeof(struct sockaddr_in6) + 16)
_Static_assert(2 * ACCEPT_ROOM <= sizeof(struct sockaddr_storage), "a batch puts it where the address of a connect goes");
static int start_accept(slot *l, int fd, void *room, OVERLAPPED *ov) {
  DWORD n;
  return g_net.accept[l->six](sock_of(l->fd), sock_of(fd), room, 0, ACCEPT_ROOM, ACCEPT_ROOM, &n, ov);
}
static int start_connect(int fd, const struct sockaddr_storage *a, int len, OVERLAPPED *ov) {
  return g_net.connect[a->ss_family == AF_INET6](sock_of(fd), (const struct sockaddr *)a, len, NULL, 0, NULL, ov);
}
/* Windows gives wrong bytes to threads that receive at one connection at the same moment: as many as came, but some of them twice, and others nobody gets. On
 * Server 2025 that was so in 25 of 115 rounds in which two threads took 32 bytes one by one, in a program without this library. So whoever receives there has it
 * alone for one call, and that waits for nothing: an overlapped one takes what lies there, or it stays and the system fills it later. */
static int start_recv(slot *s, uint8_t *p, int32_t len, OVERLAPPED *ov) {
  WSABUF v = {(ULONG)len, (char *)p};
  DWORD flags = 0;
  mu_lock(&s->in);
  gap(57);
  int ok = !WSARecv(sock_of(s->fd), &v, 1, NULL, &flags, ov, NULL);
  int e = WSAGetLastError(); /* whoever called this reads it */
  mu_unlock(&s->in);
  WSASetLastError(e);
  return ok;
}
/* What is there; -EAGAIN: nothing. */
static int32_t recv_now(slot *s, uint8_t *p, int32_t len) {
  mu_lock(&s->in);
  gap(57);
  int n = recv(sock_of(s->fd), (char *)p, len, 0);
  int32_t r = n < 0 ? last_error() : n;
  mu_unlock(&s->in);
  return r;
}
/* Windows breaks a connection now and then if its sending side is shut while another thread is inside of a `send` there: on Server 2025 1,088 of
 * 281,124 times, in a program without this library. From then on each call says WSAECONNABORTED, what the peer sends does not come any more,
 * and it loses what it has not read yet. So who ends that side waits for those who are inside. They are there for one call each, and that waits
 * for nothing: the system takes what there is room for, or all of an overlapped one. From `ends` on no other one goes in, since Windows gives
 * a lock to whoever asks first: one that sent without a pause had it back again and again, and a `shutdown_send` waited for up to 0.4 s. */
static int send_goes_in(slot *s) { /* 0: that side ends, and the last error says so */
  if (atomic_load_explicit(&s->ends, memory_order_relaxed)) { WSASetLastError(WSAESHUTDOWN); return 0; }
  AcquireSRWLockShared(&s->out);
  gap(54);
  return 1;
}
static int32_t sends_out(slot *s, WSABUF *v, DWORD n) { /* how much went, or -errno */
  DWORD went;
  if (!send_goes_in(s)) return last_error();
  int32_t r = WSASend(sock_of(s->fd), v, n, &went, 0, NULL, NULL) ? last_error() : (int32_t)went;
  ReleaseSRWLockShared(&s->out);
  return r;
}
static int start_send(slot *s, const uint8_t *p, int32_t len, OVERLAPPED *ov) {
  WSABUF v = {(ULONG)len, (char *)(uintptr_t)p};
  if (!send_goes_in(s)) return 0;
  int ok = !WSASend(sock_of(s->fd), &v, 1, NULL, 0, ov, NULL);
  int e = WSAGetLastError(); /* whoever called this reads it */
  ReleaseSRWLockShared(&s->out);
  WSASetLastError(e);
  return ok;
}
static int32_t end_sending(slot *s) {
  atomic_store(&s->ends, 1);
  mu_lock(&s->out);
  int32_t e = shutdown(sock_of(s->fd), SD_SEND) ? last_error() : 0;
  atomic_store(&s->ends, !e); /* with an error it is as before. Another one that had one may have taken it back meanwhile */
  mu_unlock(&s->out);
  return e;
}
#ifdef PION_AIO_TESTING
int32_t pion_aio_test_send_ends(int64_t h);
int32_t pion_aio_test_send_ends(int64_t h) { return atomic_load(&slot_at(h)->ends); }
#endif

/* Owns `fd`. */
static int64_t conn_new(int64_t io, int fd) {
  int64_t h = slot_new(K_CONN, io, fd, NULL, 0);
  if (h < 0) sock_close(fd);
  return h;
}
static int64_t do_accept(slot *s, task *t, int64_t deadline) {
  int64_t owner = atomic_load(&s->owner);
  slot *si = pin(owner, K_IO);
  if (!si) return CLOSED;
  int64_t r = 0;
#ifdef FIBERS
  int mine = 0; /* see `accept_next` in `pion_aio.c` */
  fiber *me = AMONG() ? door_open() : NULL;
#endif
  while (!r) {
    if (take_cancel(t)) { r = CANCELED; break; }
    if (table_full()) { r = is_closing(s) ? CLOSED : -ENFILE; break; }
    SOCKET got = accept(sock_of(s->fd), NULL, NULL);
    int32_t e = got == INVALID_SOCKET ? last_error() : 0;
    int fd = (int)got;
    if (!e) client_came();
    if (is_closing(s)) {
      if (!e) closesocket(got);
      r = CLOSED;
      break;
    }
    if (!e) { /* what comes from `accept` may be inherited by a child process; AcceptEx's may not */
      SetHandleInformation((HANDLE)got, HANDLE_FLAG_INHERIT, 0);
      e = sock_setup(si->p, got);
#ifdef FIBERS
    } else if (e == -EAGAIN && deadline != 0 && waits_among()) {
      if (!mine) {
        r = turn_wait(s, t, deadline);
        mine = !r;
        continue; /* somebody may have come meanwhile */
      }
      PASSED();
      r = fiber_wait_fd(s->fd, POLLIN, s, NULL, t, deadline);
      continue;
#endif
    } else if (e == -EAGAIN && deadline != 0) {
      uint8_t room[2 * ACCEPT_ROOM];
      single o;
      fd = sock_new(si->p, s->six ? AF_INET6 : AF_INET);
      e = fd < 0 ? fd : single_new(&o, 0);
      if (!e) e = single_end(&o, start_accept(s, fd, room, &o.ov), s, t, deadline);
      if (!e) e = accepted(fd, s->fd);
    } else {
      if (client_gone(e)) continue;
      r = e == -EAGAIN ? TIMED_OUT : e;
      break;
    }
    if (!e && is_closing(s)) e = CLOSED;
    if (!e) r = conn_new(owner, fd);
    else {
      if (fd >= 0) sock_close(fd);
      if (e != ANEW && !client_gone(e)) r = e;
    }
  }
#ifdef FIBERS
  if (mine) turn_over(s);
  if (me) door_shut(me);
#endif
  unpin(si);
  return r;
}
/* A receive of no bytes ends when there are some, and holds no buffer until then. */
static int32_t until_readable(slot *s, task *t) {
  single o;
  int32_t e = single_new(&o, 0);
  if (!e) e = single_end(&o, start_recv(s, NULL, 0, &o.ov), s, t, FOREVER);
  return e == ANEW ? 0 : e;
}
static int32_t do_recv(slot *s, task *t, uint8_t *p, int32_t len, int64_t deadline) {
#ifdef FIBERS
  if (AMONG()) {
    if (deadline) return fiber_recv(s, t, p, len, deadline);
    fiber_turn();
  }
#endif
  for (;;) {
    if (take_cancel(t)) return CANCELED;
    int32_t n = recv_now(s, p, len), e;
    if (n > 0) return n;
    if (is_closing(s)) return CLOSED;
    if (n != -EAGAIN) return n;
    if (deadline == 0) return TIMED_OUT;
#ifdef FIBERS
    if (waits_among()) {
      if ((e = fiber_wait_fd(s->fd, POLLIN, s, NULL, t, deadline))) return e;
      continue;
    }
#endif
    single o;
    e = single_new(&o, 0);
    if (!e) e = single_end(&o, start_recv(s, p, len, &o.ov), s, t, deadline);
    if (e != ANEW) return e == 0 && is_closing(s) ? CLOSED : e;
  }
}
/* It rings once the peer has made room for one that was refused, when the connection broke or ends here, and now and then
 * for nothing. Of those that send on a connection only one waits for that at a time, so it may take the ring. */
static int room_bell(slot *s) {
  int fd = atomic_load(&s->bell);
  if (fd >= 0) return fd;
  HANDLE e = CreateEventW(NULL, FALSE, FALSE, NULL);
  if (!e) return last_error();
  if (WSAEventSelect(sock_of(s->fd), e, FD_WRITE | FD_CLOSE)) {
    fd = last_error();
    CloseHandle(e);
    return fd;
  }
  atomic_store(&s->bell, fd = (int)(intptr_t)e); /* a close before this is seen by the check after it */
  return fd;
}
/* Never an overlapped one: canceled, it says that nothing went, and the peer gets all of it. Windows copies whatever it is
 * given at once, however much waits already, so a large part goes in pieces, and with these that is also faster. */
#define SEND_PIECE (128 << 10)
/* `done`: how much went, whatever became of the rest. */
static int32_t do_send(slot *s, task *t, const uint8_t *p, int32_t len, int64_t deadline, int32_t *done) {
  HANDLE on[2];
  int ready = 0;
#ifdef FIBERS
  if (AMONG()) fiber_turn_send(s);
#endif
  for (*done = 0; *done < len;) {
    if (take_cancel(t)) return CANCELED;
    int32_t left = len - *done, n = sends_out(s, &(WSABUF){(ULONG)(left < SEND_PIECE ? left : SEND_PIECE), (char *)(uintptr_t)(p + *done)}, 1);
    if (n >= 0) { *done += n; continue; }
    if (is_closing(s)) return CLOSED;
    if (n != -EAGAIN) return n;
#ifdef FIBERS
    if (deadline && waits_among()) {
      if ((n = fiber_wait_fd(s->fd, POLLOUT, s, NULL, t, deadline))) return n;
      continue;
    }
#endif
    DWORD ms = ms_until(deadline), w = WAIT_OBJECT_0;
    if (!ms) return TIMED_OUT;
    if (ready) w = WaitForMultipleObjects(t ? 2 : 1, on, FALSE, ms);
    else { /* it rings for what is refused from here on, so it has to try once more */
      int bell = room_bell(s), wake = t ? wake_fd_of(t) : 0;
      if (bell < 0 || wake < 0) return bell < 0 ? bell : wake;
      on[0] = file_of(bell);
      on[1] = file_of(wake);
      ready = 1;
    }
    if (w == WAIT_OBJECT_0 + 1) ResetEvent(on[1]);
    else if (w == WAIT_FAILED) return last_error();
  }
  return 0;
}
#ifdef FIBERS
static int32_t fiber_connect(slot *s, task *t, const struct sockaddr_storage *a, int len, int64_t deadline) {
  int err = 0, n = sizeof err;
  int32_t e = connect(sock_of(s->fd), (const struct sockaddr *)a, len) ? last_error() : 0;
  if (e != -EAGAIN) return e;
  if ((e = fiber_wait_fd(s->fd, POLLOUT, s, NULL, t, deadline))) return e;
  if (getsockopt(sock_of(s->fd), SOL_SOCKET, SO_ERROR, (char *)&err, &n)) return last_error();
  return err ? win_error((DWORD)err) : 0;
}
#endif
static int64_t connect_once(int64_t io, task *t, const struct sockaddr_storage *a, int len, int64_t deadline) {
  if (take_cancel(t)) return CANCELED;
  slot *si = pin(io, K_IO);
  if (!si) return CLOSED;
  int fd = sock_new(si->p, a->ss_family);
  unpin(si);
  if (fd < 0) return fd;
  /* As a handle from the start, so that `shutdown` of the Io ends the wait. */
  int64_t h = slot_new(K_CONN, io, fd, NULL, 1);
  if (h < 0) { sock_close(fd); return h; }
  slot *s = slot_at(h);
  s->ours = 1;
  single o;
  int32_t e = connect_ready(fd, a);
#ifdef FIBERS
  if (!e && t_sched && deadline) e = fiber_connect(s, t, a, len, deadline);
  else
#endif
  {
    if (!e) e = single_new(&o, 0);
    if (!e) e = single_end(&o, start_connect(fd, a, len, &o.ov), s, t, deadline);
    if (!e) e = connected(fd);
  }
  if (is_closing(s) && e != CANCELED) e = CLOSED; /* a cancel is told only once */
  if (e == ANEW) e = -ECONNABORTED; /* nobody else waits on this socket */
  if (e) close_handle(h);
  unpin(s);
  return e ? e : h;
}
static int64_t do_connect(int64_t io, task *t, const struct sockaddr_storage *a, int len, int64_t deadline) {
  int64_t h = connect_once(io, t, a, len, deadline);
  return h < 0 && is_port_refused((int32_t)h) ? connect_once(io, t, a, len, deadline) : h;
}
/* One call, or an error. */
static int32_t file_now(int32_t kind, slot *s, uint8_t *p, int32_t len, int64_t at) {
  HANDLE f = file_of(s->fd);
  int32_t n;
  if (kind == PION_AIO_SYNC) n = FlushFileBuffers(f) ? 0 : last_error();
  else {
    single o;
    n = single_new(&o, at);
    if (!n && kind == PION_AIO_READ) return single_end(&o, ReadFile(f, p, (DWORD)len, NULL, &o.ov), s, NULL, FOREVER);
    if (!n) n = single_end(&o, WriteFile(f, p, (DWORD)len, NULL, &o.ov), s, NULL, FOREVER);
  }
  return n == -EACCES ? -EBADF : n; /* opened for reading */
}

/* ---- Listening, opening ---- */
static int open_listener(io_t *io, const struct sockaddr *a, int len, int share) {
  (void)share;
  int fd = sock_new(io, a->sa_family);
  if (fd < 0) return fd;
  BOOL yes = TRUE;
  DWORD no = 0;
  /* Windows' SO_REUSEADDR would let two listen on one port. An IPv6 one takes IPv4 clients too, as on Linux. */
  if (setsockopt(sock_of(fd), SOL_SOCKET, SO_EXCLUSIVEADDRUSE, (char *)&yes, sizeof yes) ||
      (a->sa_family == AF_INET6 && setsockopt(sock_of(fd), IPPROTO_IPV6, IPV6_V6ONLY, (char *)&no, sizeof no)) ||
      bind_port(sock_of(fd), a, len) || listen(sock_of(fd), -4096) /* SOMAXCONN_HINT(4096) */) {
    int32_t e = last_error();
    sock_close(fd);
    return e;
  }
  return fd;
}
/* `*direct`: 0 no, 1 past the cache, 2 also on the port, so that a batch needs no thread for a read. */
static int open_path(io_t *io, const char *name, int write, int *direct, uint8_t *drags) {
  WCHAR w[4096];
  if (!MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, name, -1, w, 4096)) return INVALID;
  HANDLE f = CreateFileW(w, GENERIC_READ | (write ? GENERIC_WRITE : 0), FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                         write ? OPEN_ALWAYS : OPEN_EXISTING,
                         FILE_FLAG_OVERLAPPED | FILE_ATTRIBUTE_NORMAL | (*direct ? FILE_FLAG_NO_BUFFERING : 0), NULL);
  if (f == INVALID_HANDLE_VALUE) {
    int32_t e = last_error();
    DWORD a = e == -EACCES ? GetFileAttributesW(w) : INVALID_FILE_ATTRIBUTES;
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY) ? -EISDIR : e;
  }
  if (GetFileType(f) != FILE_TYPE_DISK) { CloseHandle(f); return INVALID; }
  FILE_END_OF_FILE_INFO none = {0};
  if ((write & 2) && !SetFileInformationByHandle(f, FileEndOfFileInfo, &none, sizeof none)) {
    int32_t e = last_error();
    CloseHandle(f);
    return e;
  }
  /* First the mode: once on the port, a file that sends packets for what ended at once could not be used. */
  if (*direct && (io->mode == PION_AIO_IOCP || io->mode == PION_AIO_FIBERS) && SetFileCompletionNotificationModes(f, FILE_SKIP_COMPLETION_PORT_ON_SUCCESS) &&
      CreateIoCompletionPort(f, io->port, 0, 0))
    *direct = 2;
  if (write) *drags = DRAGS;
  return (int)(intptr_t)f;
}
static int64_t size_of(slot *s) {
  LARGE_INTEGER n;
  return GetFileSizeEx(file_of(s->fd), &n) ? n.QuadPart : last_error();
}

/* ---- Batches ---- */
static int64_t run_op(op *o);
static void to_pool(batch *b, int32_t i);

/* With the Io's lock held. A packet reaches the one that looks at the port, a condition the others. */
static void wake_batch(batch *b) {
  b->woken = 1;
  if (b->io->mode == PION_AIO_FAKE) cv_all(&b->io->cond);
  else if (b->io->leader == b) PostQueuedCompletionStatus(b->io->port, 0, 0, NULL); /* should it fail: the leader looks up every 5 s */
  else cv_all(&b->cond);
}

/* The kernel is done with `i`. */
static void port_result(batch *b, int32_t i, DWORD e, DWORD n) {
  op *o = &b->ops[i];
  int fd = o->fd;
  int32_t r = e ? win_error(e) : 0;
  o->flying = 0;
  o->fd = -1;
  if (o->kind == PION_AIO_CONNECT || o->kind == PION_AIO_ACCEPT) {
    if (!r) r = o->kind == PION_AIO_CONNECT ? connected(fd) : accepted(fd, o->s->fd);
    if (!r) { finish(b, i, conn_new(b->io->self, fd)); return; }
    sock_close(fd);
    if (o->kind == PION_AIO_ACCEPT ? client_gone(r) : is_port_refused(r) && !o->again) {
      o->again = o->kind == PION_AIO_CONNECT;
      o->state = QUEUED;
      start(b, i);
      return;
    }
  }
  if (r) finish(b, i, r);
  else moved(b, i, n);
}
static HANDLE handle_in(const op *o) {
  return o->kind == PION_AIO_READ ? file_of(o->s->fd) : (HANDLE)sock_of(o->s ? o->s->fd : o->fd);
}
static void port_start(batch *b, int32_t i) {
  op *o = &b->ops[i];
  int is_read = o->kind == PION_AIO_READ, ok;
  if (side_of(o->kind) < 0 && o->kind != PION_AIO_CONNECT && !(is_read && o->s->direct == 2)) {
    if (b->io->mode != PION_AIO_SINGLE) { to_pool(b, i); return; }
    o->waiter = (task){0};
    int64_t r = run_op(o);
    finish(b, i, is_read && r >= 0 ? r + o->done : r);
    return;
  }
  memset(&o->ov, 0, sizeof o->ov);
  if (o->kind == PION_AIO_ACCEPT || o->kind == PION_AIO_CONNECT) {
    int32_t e = o->fd = sock_new(b->io, o->s ? (o->s->six ? AF_INET6 : AF_INET) : o->addr.ss_family);
    if (e >= 0 && !o->s && (e = connect_ready(o->fd, &o->addr))) sock_close(o->fd);
    if (e < 0) { o->fd = -1; finish(b, i, e); return; }
  }
  switch (o->kind) {
    case PION_AIO_ACCEPT: ok = start_accept(o->s, o->fd, &o->addr, &o->ov); break; /* a connect's address and this never meet */
    case PION_AIO_CONNECT: ok = start_connect(o->fd, &o->addr, o->addr_len, &o->ov); break;
    case PION_AIO_RECV: ok = start_recv(o->s, o->all ? NULL : op_ptr(b, o), o->all ? 0 : o->len, &o->ov); break;
    case PION_AIO_SEND: ok = start_send(o->s, op_ptr(b, o), o->len - o->done, &o->ov); break;
    default:
      o->ov.Offset = (DWORD)(o->at + o->done);
      o->ov.OffsetHigh = (DWORD)((uint64_t)(o->at + o->done) >> 32);
      ok = ReadFile(file_of(o->s->fd), op_ptr(b, o), (DWORD)(o->len - o->done), NULL, &o->ov);
  }
  DWORD e = ok ? 0 : GetLastError(), n = 0;
  if (e == ERROR_HANDLE_EOF && is_read) { port_result(b, i, 0, 0); return; }
  if (e && e != ERROR_IO_PENDING) { port_result(b, i, e, 0); return; } /* refused: no packet comes */
  if (!e && (is_read || g_net.at_once)) {
    e = result_of(!is_read, handle_in(o), &o->ov, &n);
    port_result(b, i, e, n);
    return;
  }
  o->flying = 1;
  /* A close ends what was there when it looked; this came later, or it was seen. */
  if (o->s && !is_read && is_closing(o->s)) CancelIoEx(handle_in(o), &o->ov);
}
static void port_ended(batch *b, int32_t i) {
  op *o = &b->ops[i];
  int net = o->kind != PION_AIO_READ;
  DWORD n, e = result_of(net, handle_in(o), &o->ov, &n);
#ifdef PION_AIO_TESTING
  if (net && !e && atomic_exchange(&g_abort_next, 0)) e = ERROR_OPERATION_ABORTED;
#endif
  if (e == ERROR_OPERATION_ABORTED && net && o->s && !o->canceled && !is_closing(o->s)) { /* see ANEW */
    if (!n) {
      o->flying = 0;
      if (o->fd >= 0) sock_close(o->fd);
      o->fd = -1;
      o->state = QUEUED;
      start(b, i);
      return;
    }
    e = 0; /* what was moved counts */
  }
  port_result(b, i, e, n);
}

/* Until something ended for this batch, somebody woke it or `until`. One of the threads that wait looks at the port
 * for all of them, and tells each batch what ended for it; when it leaves, another one takes over. `came`: whether it
 * ended for anything but the time. */
static int32_t port_wait(batch *b, task *t, int64_t until, int last, int *came) {
  io_t *io = b->io;
  int32_t e = 0;
  mu_lock(&io->lock);
  if (t) t->waits_in = b;
  for (int looked = 0;; looked = 1) {
    *came = b->over || b->woken || (t && atomic_load(&t->cancel) == 1) || (!last && (atomic_load_explicit(&b->wake_flag, memory_order_acquire) || atomic_load(&io->closing)));
    /* The port is looked at once in any case: else a batch that is woken before each wait, or for which the pool has something each time, never hears of its sockets. */
    DWORD ms = *came ? 0 : ms_until(until);
    if (ms > 5000) ms = 5000;
    if (!ms && looked) break;
    if (!io->port || io->leader) {
      if (!ms) break;
      b->sleeping = 1;
      cv_wait_ms(&b->cond, &io->lock, ms);
      b->sleeping = 0;
      continue;
    }
    OVERLAPPED_ENTRY got[64];
    ULONG n = 0;
    io->leader = b;
    mu_unlock(&io->lock);
#ifdef PION_AIO_TESTING
    if (atomic_load(&g_lost_port)) ms = 0; /* nobody waits at one that is lost */
#endif
    DWORD err = GetQueuedCompletionStatusEx(io->port, got, 64, &n, ms, FALSE) ? 0 : GetLastError();
#ifdef PION_AIO_TESTING
    if (atomic_load(&g_lost_port)) err = ERROR_INVALID_HANDLE;
#endif
    if (err) n = 0; /* it may say anything then */
    mu_lock(&io->lock);
    io->leader = NULL;
    for (ULONG k = 0; k < n; k++) {
      if (!got[k].lpOverlapped) continue; /* a wake-up, or one that came too late */
      op *o = CONTAINING_RECORD(got[k].lpOverlapped, op, ov);
      o->job_next = o->b->over;
      o->b->over = o;
      if (o->b != b) cv_all(&o->b->cond);
    }
    if (err && err != WAIT_TIMEOUT) { e = win_error(err); break; }
  }
  b->woken = 0;
  if (t) t->waits_in = NULL;
  for (batch *x = io->port && !io->leader ? io->batches : NULL; x; x = x->next)
    if (x->sleeping) { cv_all(&x->cond); break; }
  mu_unlock(&io->lock);
  return e;
}
#ifdef FIBERS
typedef struct { batch *b; task *t; int64_t until; int last; } port_job;
static int32_t port_aside(void *v) {
  const port_job *j = v;
  int came;
  return port_wait(j->b, j->t, j->until, j->last, &came);
}
#endif
static int32_t port_step(batch *b, task *t, int64_t until, int last) {
  int came;
#ifdef FIBERS
  if (t_sched) { /* whoever looks at the port sleeps there, and what it waits for may have to come from another task of
                  * this thread. What was canceled (`last`) comes from the system, which needs none of them */
    int32_t e = port_wait(b, t, 0, last, &came);
    return e || came || !until ? e : fiber_aside_or(port_aside, &(port_job){b, t, until, last}, last ? 0 : PION_AIO_E_NO_CONCURRENCY);
  }
#endif
  return port_wait(b, t, until, last, &came);
}
