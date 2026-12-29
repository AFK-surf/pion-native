/* Addresses, half a close, and datagrams. A part of `pion_aio.c`, included once.
 *
 * An address goes to Pion as four numbers: the 128 bits of an IPv6 one in two, the port (with 1 << 16 for IPv6), the scope.
 * An IPv4 one is the mapped one, ::ffff:a.b.c.d, whichever kind of socket it comes from. */
static uint64_t be64(const uint8_t *p) {
  uint64_t v = 0;
  for (int i = 0; i < 8; i++) v = v << 8 | p[i];
  return v;
}
static void addr_out(const struct sockaddr_storage *a, int64_t *out) {
  if (a->ss_family == AF_INET6) {
    const struct sockaddr_in6 *six = (const struct sockaddr_in6 *)a;
    out[0] = (int64_t)be64(six->sin6_addr.s6_addr);
    out[1] = (int64_t)be64(six->sin6_addr.s6_addr + 8);
    out[2] = ntohs(six->sin6_port) | (IN6_IS_ADDR_V4MAPPED(&six->sin6_addr) ? 0 : 1 << 16);
    out[3] = six->sin6_scope_id;
  } else {
    const struct sockaddr_in *four = (const struct sockaddr_in *)a;
    out[0] = 0;
    out[1] = INT64_C(0xffff00000000) | ntohl(four->sin_addr.s_addr);
    out[2] = ntohs(four->sin_port);
    out[3] = 0;
  }
}
/* For a socket of that kind; 0: it cannot reach such an address. */
static socklen_t addr_in(const int64_t *in, int six, struct sockaddr_storage *a) {
  memset(a, 0, sizeof *a);
  if (six) {
    struct sockaddr_in6 *to = (struct sockaddr_in6 *)a;
    to->sin6_family = AF_INET6;
    for (int i = 0; i < 16; i++) to->sin6_addr.s6_addr[i] = (uint8_t)((uint64_t)in[i / 8] >> (56 - i % 8 * 8));
    to->sin6_port = htons((uint16_t)in[2]);
    to->sin6_scope_id = (uint32_t)in[3];
    return sizeof *to;
  }
  if (in[2] >> 16) return 0;
  struct sockaddr_in *to = (struct sockaddr_in *)a;
  to->sin_family = AF_INET;
  to->sin_addr.s_addr = htonl((uint32_t)in[1]);
  to->sin_port = htons((uint16_t)in[2]);
  return sizeof *to;
}

/* `names`: 0 only an address, 1 also a name, which waits for the system's resolver. How many there are, at most `max`. */
int32_t pion_aio_lookup(int64_t io, const void *host, int32_t len, int32_t port, int32_t names, void *out, int32_t max) {
  CALL(WAITS);
  struct addrinfo *all;
  int32_t e = names ? real_io(io) : 0, n = 0;
  if (!e && names && take_cancel(task_in(io))) e = CANCELED;
  if (!e) e = resolve(host, len, port, names, &all);
  if (e) return e;
  for (const struct addrinfo *a = all; a && n < max; a = a->ai_next) {
    struct sockaddr_storage at = {0};
    int64_t one[4];
    if (a->ai_family != AF_INET && a->ai_family != AF_INET6) continue;
    memcpy(&at, a->ai_addr, a->ai_addrlen);
    addr_out(&at, one);
    memcpy((char *)out + sizeof one * (size_t)n++, one, sizeof one);
  }
  freeaddrinfo(all);
  return n;
}
/* The address alone, without the port. */
int32_t pion_aio_addr_text(const void *in, void *out, int32_t cap) {
  int64_t a[4];
  struct sockaddr_storage at;
  char text[INET6_ADDRSTRLEN + 16];
  memcpy(a, in, sizeof a);
  int six = (int)(a[2] >> 16);
  addr_in(a, six, &at);
  const void *from = six ? (const void *)&((struct sockaddr_in6 *)&at)->sin6_addr : (const void *)&((struct sockaddr_in *)&at)->sin_addr;
  if (net_init() || !inet_ntop(six ? AF_INET6 : AF_INET, from, text, INET6_ADDRSTRLEN)) return INVALID;
  if (six && a[3]) snprintf(text + strlen(text), 16, "%%%u", (unsigned)a[3]);
  int32_t n = (int32_t)strlen(text);
  if (n > cap) return INVALID;
  memcpy(out, text, (size_t)n);
  return n;
}
/* Of a connection, a listener or a datagram socket. */
int32_t pion_aio_addr(int64_t io, int64_t h, int32_t peer, void *out) {
  const slot *w = h > 0 ? slot_at(h) : NULL;
  int32_t k = w ? atomic_load(&w->kind) : 0;
  slot *s = k == K_CONN || k == K_LISTENER || k == K_UDP ? target_of(io, h, k) : NULL;
  if (!s) return CLOSED;
  struct sockaddr_storage a = {0};
  socklen_t n = sizeof a;
  int32_t e = 0;
  gap(23);
  if (s->p) e = INVALID;
#ifdef _WIN32
  else if (peer ? getpeername(SOCK(s->fd), (struct sockaddr *)&a, &n) : getsockname(SOCK(s->fd), (struct sockaddr *)&a, &n)) e = last_error();
#else
  else if (peer ? getpeername(s->fd, (struct sockaddr *)&a, &n) : getsockname(s->fd, (struct sockaddr *)&a, &n)) e = -errno;
#endif
  if (!e && n == 0) e = -ENOTCONN; /* macOS, once the peer has reset it */
  if (e && is_closing(s)) e = CLOSED;
  int64_t one[4];
  if (!e) {
    addr_out(&a, one);
    memcpy(out, one, sizeof one);
  }
  unpin(s);
  return e;
}
/* The peer reads to the end of what was sent, and then that this was all. What it sends still comes. */
int32_t pion_aio_shutdown_send(int64_t io, int64_t c) {
  slot *s = target_of(io, c, K_CONN);
  if (!s) return CLOSED;
  int32_t e = 0;
  if (s->p) e = 0; /* what the test feeds does not wait for it */
#ifdef _WIN32
  else if (shutdown(SOCK(s->fd), SD_SEND)) e = last_error();
  poke(atomic_load(&s->bell)); /* one that waits until it can send: the system lets it sleep on */
#ifdef FIBERS
  if (!s->p) asks_end(s, !e);
#endif
#else
  else if (shutdown(s->fd, SHUT_WR)) e = -errno;
#endif
  if (e && is_closing(s)) e = CLOSED;
  unpin(s);
  return e;
}

/* ---- Datagrams ---- */
static int udp_socket(io_t *io, const struct sockaddr *a, socklen_t len) {
  int32_t e;
#ifdef _WIN32
  SOCKET s = WSASocketW(a->sa_family, SOCK_DGRAM, IPPROTO_UDP, NULL, 0, WSA_FLAG_OVERLAPPED | WSA_FLAG_NO_HANDLE_INHERIT);
  if (s == INVALID_SOCKET) return last_error();
  u_long on = 1;
  DWORD no = 0, n;
  (void)io;
  /* A datagram that reached nobody must not fail the next receive, as it does not on other systems. */
  if (ioctlsocket(s, FIONBIO, &on) || WSAIoctl(s, _WSAIOW(IOC_VENDOR, 12) /* SIO_UDP_CONNRESET */, &no, sizeof no, NULL, 0, &n, NULL, NULL) ||
      (a->sa_family == AF_INET6 && setsockopt(s, IPPROTO_IPV6, IPV6_V6ONLY, (char *)&no, sizeof no)) || bind_port(s, a, len)) {
    e = last_error();
    closesocket(s);
    return e;
  }
  return (int)s;
#else
  (void)io;
  int no = 0, fd = socket(a->sa_family, SOCK_DGRAM, 0);
  if (fd < 0 && rings_give_way(errno)) fd = socket(a->sa_family, SOCK_DGRAM, 0);
  if (fd < 0) return -errno;
#ifdef __APPLE__
  int all = 65535; /* the room to send is also the longest datagram, and that is 9216 there */
  setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &all, sizeof all);
#endif
  e = fcntl(fd, F_SETFD, FD_CLOEXEC) || fcntl(fd, F_SETFL, O_NONBLOCK) || /* the flag of `sendto` is not enough on macOS */
              (a->sa_family == AF_INET6 && setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &no, sizeof no))
          ? -errno
          : bind_to(fd, a, len);
  if (!e) return fd;
  close(fd);
  return e;
#endif
}
int64_t pion_aio_udp_open(int64_t io, const void *host, int32_t len, int32_t port) {
  CALL(WAITS);
  struct addrinfo *all;
  int32_t e = real_io(io);
  if (!e) e = resolve(host, len, port, 1, &all);
  if (e) return e;
  slot *si = pin(io, K_IO);
  int six = 0, fd = si ? -EHOSTUNREACH : CLOSED;
  for (const struct addrinfo *a = all; si && a && fd < 0; a = a->ai_next) {
    int32_t was = fd;
    six = a->ai_family == AF_INET6;
    fd = udp_socket(si->p, a->ai_addr, (socklen_t)a->ai_addrlen);
    if (fd < 0 && a != all) fd = was; /* the first one says why */
  }
  if (si) unpin(si);
  freeaddrinfo(all);
  if (fd < 0) return fd;
  int64_t h = slot_new(K_UDP, io, fd, NULL, 1);
  if (h < 0) { sock_close(fd); return h; }
  slot *s = slot_at(h);
  s->six = (uint8_t)six;
  e = 0;
#ifdef __APPLE__
  atomic_store(&s->bell, e = wake_new()); /* `shutdown` wakes nobody here either */
  if (e < 0) close_handle(h);
#endif
  unpin(s);
  return e < 0 ? e : h;
}

#ifdef _WIN32
static int32_t udp_send(slot *s, task *t, const uint8_t *p, int32_t len, const struct sockaddr *a, socklen_t alen, int64_t deadline) {
  for (;;) {
    if (take_cancel(t)) return CANCELED;
    if (sendto(sock_of(s->fd), (const char *)p, len, 0, a, alen) >= 0) return 0;
    int32_t e = last_error();
    if (is_closing(s)) return CLOSED;
    if (e != -EAGAIN) return e;
    if (deadline == 0) return TIMED_OUT;
#ifdef FIBERS
    if (waits_among()) {
      if ((e = fiber_wait_fd(s->fd, POLLOUT, s, NULL, t, deadline))) return e;
      continue;
    }
#endif
    single o;
    WSABUF v = {(ULONG)len, (char *)(uintptr_t)p};
    e = single_new(&o, 0);
    if (!e) e = single_end(&o, !WSASendTo(sock_of(s->fd), &v, 1, NULL, 0, a, alen, &o.ov, NULL), s, t, deadline);
    if (e != ANEW) return e < 0 ? e : 0;
  }
}
static int32_t udp_recv(slot *s, task *t, uint8_t *p, int32_t len, struct sockaddr_storage *from, int32_t *cut, int64_t deadline) {
  for (;;) {
    if (take_cancel(t)) return CANCELED;
    int n = sizeof *from, r = recvfrom(sock_of(s->fd), (char *)p, len, 0, (struct sockaddr *)from, &n);
    DWORD bad = r < 0 ? GetLastError() : 0;
    if (is_closing(s)) return CLOSED;
    if (bad == WSAEMSGSIZE) { *cut = 1; return len; }
    if (r >= 0) return r;
    if (bad == WSAECONNRESET || bad == WSAENETRESET) continue; /* one that this socket sent reached nobody */
    if (bad != WSAEWOULDBLOCK) return win_error(bad);
    if (deadline == 0) return TIMED_OUT;
#ifdef FIBERS
    if (waits_among()) {
      int32_t w = fiber_wait_fd(s->fd, POLLIN, s, NULL, t, deadline);
      if (w) return w;
      continue;
    }
#endif
    /* Only to wait: one that is there stays, and the call above takes it. */
    single o;
    char one;
    WSABUF v = {1, &one};
    DWORD flags = MSG_PEEK;
    int32_t e = single_new(&o, 0);
    if (!e) e = single_end(&o, !WSARecvFrom(sock_of(s->fd), &v, 1, NULL, &flags, NULL, NULL, &o.ov, NULL), s, t, deadline);
    if (e < 0 && e != ANEW && e != -EMSGSIZE && e != -ECONNRESET) return e;
  }
}
#else
static int32_t udp_send(slot *s, task *t, const uint8_t *p, int32_t len, const struct sockaddr *a, socklen_t alen, int64_t deadline) {
  for (int32_t pause = 1;;) {
    if (take_cancel(t)) return CANCELED;
    int32_t n = no_memory(-1, NULL, 0) ? NO_MEMORY : sendto(s->fd, p, (size_t)len, SEND_FLAGS, a, alen) < 0 ? send_failed() : 0;
    if (!n) return 0;
    if (is_closing(s)) return CLOSED;
    if (n == -EINTR) continue;
    /* macOS says that it has no memory for the full queue of a network card too. libuv tries that again later, Go hands it up. Whoever
     * calls this has said how long it may take, so it waits as for a full buffer. */
    int32_t w = n == -EAGAIN ? wait_fd(s->fd, POLLOUT, s, NULL, t, deadline) : n == NO_MEMORY ? until_memory(s, t, &pause, deadline) : n;
    if (w) return w;
  }
}
static int32_t udp_recv(slot *s, task *t, uint8_t *p, int32_t len, struct sockaddr_storage *from, int32_t *cut, int64_t deadline) {
  for (;;) {
    if (take_cancel(t)) return CANCELED;
    struct iovec v = {p, (size_t)len};
    struct msghdr m = {.msg_name = from, .msg_namelen = sizeof *from, .msg_iov = &v, .msg_iovlen = 1};
    ssize_t n = recvmsg(s->fd, &m, MSG_DONTWAIT);
    int e = this_errno();
    if (is_closing(s)) return CLOSED;
    /* A socket that `close` shut down reads as an empty one from nowhere, which the look above has seen. */
    if (n >= 0) { *cut = (m.msg_flags & MSG_TRUNC) != 0; return (int32_t)n; }
    if (e == EINTR) continue;
    if (e != EAGAIN) return -e;
    int32_t w = wait_fd(s->fd, POLLIN, s, NULL, t, deadline);
    if (w) return w;
  }
}
#endif
int32_t pion_aio_send_to(int64_t io, int64_t h, const void *p, int32_t len, const void *to, int64_t ms) {
  CALL(TRIES);
  slot *s = target_of(io, h, K_UDP);
  if (!s) return CLOSED;
  task *t = task_in(io);
  int64_t a[4];
  struct sockaddr_storage at;
  memcpy(a, to, sizeof a);
  socklen_t alen = addr_in(a, s->six, &at);
  int32_t r = len < 0 ? INVALID : alen == 0 ? -EAFNOSUPPORT : 0;
#ifdef FIBERS
  if (AMONG()) fiber_turn_amid();
#endif
  if (!r) r = udp_send(s, t, p, len, (const struct sockaddr *)&at, alen, deadline_of(ms));
  unpin(s);
  return r;
}
/* `out`: the address as elsewhere, and behind it whether the datagram was longer than the buffer. */
int32_t pion_aio_receive_from(int64_t io, int64_t h, void *p, int32_t len, void *out, int64_t ms) {
  CALL(TRIES);
  slot *s = target_of(io, h, K_UDP);
  if (!s) return CLOSED;
  task *t = task_in(io);
  struct sockaddr_storage from = {0};
  int32_t cut = 0, r = INVALID;
#ifdef FIBERS
  if (AMONG()) fiber_turn();
#endif
  if (len > 0) r = udp_recv(s, t, p, len, &from, &cut, deadline_of(ms));
  if (r >= 0) {
    int64_t all[5];
    addr_out(&from, all);
    all[4] = cut;
    memcpy(out, all, sizeof all);
  }
  unpin(s);
  return r;
}
