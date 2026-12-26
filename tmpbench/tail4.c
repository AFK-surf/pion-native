/* tail.c PORT CONNS MS THREADS PATH: as gcannon does it, one request at a time on each of CONNS connections, but every answer is
 * written down. Who are the slow ones: the first requests of a connection, a few connections, or everybody at some moment? */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
typedef struct { int32_t conn, nth; int64_t from, took, there; } rec; /* there: until it lay in the client's socket, so without the client's own line */
typedef struct { int fd; int32_t id, nth; int64_t sent, open; int up; int have; } conn;
typedef struct { pthread_t t; int port, first, n; const char *req; int len; int64_t begin, end; rec *r; size_t nr, cap; int bad, blind; conn *c; } worker;
#include <stdatomic.h>
static _Atomic int g_up; static _Atomic int64_t g_open, g_end;
static int64_t now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1000000LL + t.tv_nsec / 1000; }
static int64_t lag(struct msghdr *m) { /* how long the answer lay there, us */
  struct timespec at, t;
  for (struct cmsghdr *c = CMSG_FIRSTHDR(m); c; c = CMSG_NXTHDR(m, c)) if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_TIMESTAMPNS) {
    memcpy(&at, CMSG_DATA(c), sizeof at);
    clock_gettime(CLOCK_REALTIME, &t);
    int64_t us = (t.tv_sec - at.tv_sec) * 1000000LL + (t.tv_nsec - at.tv_nsec) / 1000;
    return us > 0 ? us : 0;
  }
  return -1;
}
static void ask(worker *w, conn *c) { c->sent = now(); c->have = 0; if (send(c->fd, w->req, w->len, MSG_NOSIGNAL) != w->len) w->bad++; }
static void *run(void *p) {
  worker *w = p;
  int ep = epoll_create1(0);
  struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons(w->port), .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
  for (int i = 0; i < w->n; i++) {
    conn *c = &w->c[i];
    c->id = w->first + i;
    c->fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
    int one = 1;
    setsockopt(c->fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    setsockopt(c->fd, SOL_SOCKET, SO_TIMESTAMPNS, &one, sizeof one); /* when the kernel had the answer */
    c->open = now();
    if (connect(c->fd, (struct sockaddr *)&a, sizeof a) && errno != EINPROGRESS) { perror("connect"); w->bad++; }
    struct epoll_event e = {.events = EPOLLOUT, .data.ptr = c};
    epoll_ctl(ep, EPOLL_CTL_ADD, c->fd, &e);
  }
  struct epoll_event ev[512];
  char buf[4096];
  while (!atomic_load(&g_end) || now() < atomic_load(&g_end)) {
    int n = epoll_wait(ep, ev, 512, 10);
    for (int i = 0; i < n; i++) {
      conn *c = ev[i].data.ptr;
      if (!c->up) {
        int err = 0; socklen_t l = sizeof err;
        getsockopt(c->fd, SOL_SOCKET, SO_ERROR, &err, &l);
        if (err) { w->bad++; continue; }
        c->up = 1;
        atomic_fetch_add(&g_up, 1);
        struct epoll_event e = {.events = EPOLLIN, .data.ptr = c};
        epoll_ctl(ep, EPOLL_CTL_MOD, c->fd, &e);
        ask(w, c);
        continue;
      }
      union { char b[256]; struct cmsghdr h; } more;
      struct iovec v = {buf, sizeof buf - 1};
      struct msghdr m = {.msg_iov = &v, .msg_iovlen = 1, .msg_control = more.b, .msg_controllen = sizeof more.b};
      ssize_t k = recvmsg(c->fd, &m, 0);
      if (k <= 0) { if (k < 0 && errno == EAGAIN) continue; w->bad++; epoll_ctl(ep, EPOLL_CTL_DEL, c->fd, 0); continue; }
      buf[k] = 0;
      if (!strstr(buf, "\r\n\r\n") || memcmp(buf, "HTTP/1.1 200", 12)) w->bad++; /* these answers are small and come in one piece */
      int64_t t = now(), lay = lag(&m);
      if (lay < 0) { lay = 0; w->blind++; }
      if (w->nr == w->cap) w->r = realloc(w->r, sizeof(rec) * (w->cap = w->cap ? 2 * w->cap : 1 << 20));
      w->r[w->nr++] = (rec){c->id, c->nth++, c->sent - w->begin, t - c->sent, t - c->sent - lay};
      ask(w, c);
    }
  }
  return 0;
}
static int by_took(const void *a, const void *b) { int64_t x = ((const rec *)a)->took, y = ((const rec *)b)->took; return (x > y) - (x < y); }
static int by_there(const void *a, const void *b) { int64_t x = ((const rec *)a)->there, y = ((const rec *)b)->there; return (x > y) - (x < y); }
static int by_end(const void *a, const void *b) { int64_t x = ((const rec *)a)->from + ((const rec *)a)->took, y = ((const rec *)b)->from + ((const rec *)b)->took; return (x > y) - (x < y); }
int main(int argc, char **argv) {
  int port = atoi(argv[1]), conns = atoi(argv[2]), ms = atoi(argv[3]), nt = atoi(argv[4]);
  struct rlimit rl = {200000, 200000}; getrlimit(RLIMIT_NOFILE, &rl); rl.rlim_cur = rl.rlim_max; setrlimit(RLIMIT_NOFILE, &rl);
  char req[300];
  int len = snprintf(req, sizeof req, "GET %s HTTP/1.1\r\nHost: localhost:%d\r\n\r\n", argv[5], port);
  worker w[16] = {0};
  int64_t begin = now();
  for (int i = 0; i < nt; i++) {
    w[i] = (worker){.port = port, .first = conns / nt * i, .n = conns / nt, .req = req, .len = len, .begin = begin, .end = begin + ms * 1000LL};
    w[i].c = calloc(w[i].n, sizeof(conn));
    pthread_create(&w[i].t, 0, run, &w[i]);
  }
  int64_t all;
  usleep(100000);
  while (atomic_load(&g_up) < conns / nt * nt && now() < begin + 10000000) usleep(1000);
  all = now(); atomic_store(&g_open, all); atomic_store(&g_end, all + ms * 1000LL);
  size_t n = 0; int bad = 0, never = 0;
  int64_t oldest = 0;
  for (int i = 0; i < nt; i++) { pthread_join(w[i].t, 0); n += w[i].nr; bad += w[i].bad; }
  int64_t end = now() - begin;
  for (int i = 0; i < nt; i++) for (int k = 0; k < w[i].n; k++) {
    conn *c = &w[i].c[k];
    if (!c->nth) never++;
    int64_t since = end - (c->sent ? c->sent - begin : c->open - begin);
    if (since > oldest) oldest = since;
  }
  rec *r = malloc(n * sizeof *r); size_t at = 0;
  for (int i = 0; i < nt; i++) { if (w[i].nr) memcpy(r + at, w[i].r, w[i].nr * sizeof *r); at += w[i].nr; }
  /* as gcannon counts: what is answered in the window, from when it was asked */
  { size_t m = 0; int firsts = 0, late = 0; int64_t last = 0, lastfirst = 0;
    rec *q = malloc(n * sizeof *q);
    for (size_t i = 0; i < n; i++) if (r[i].from + r[i].took >= all - begin) { q[m++] = r[i]; if (!r[i].nth) { firsts++; if (r[i].from + r[i].took > lastfirst) lastfirst = r[i].from + r[i].took; if (r[i].took > 300000) late++; } }
    qsort(q, m, sizeof *q, by_took);
    rec *d = malloc(n * sizeof *d); size_t nd = 0; for (size_t i = 0; i < m; i++) if (q[i].nth) d[nd++] = q[i];
    double sum = 0; for (size_t i = 0; i < m; i++) sum += q[i].took;
    (void)last;
    printf("WINDOW all connected after %lld ms; %zu answers, %.0f/s, mean %.1f p50 %.1f p99 %.1f p99.9 %.1f max %.1f ms; in it %d connections had their first answer (the last one %lld ms after it opened, %d waited over 300 ms); without those p99 %.1f max %.1f ",
      (long long)(all - begin) / 1000, m, m * 1000.0 / ms, sum / m / 1e3, q[m / 2].took / 1e3, q[m * 99 / 100].took / 1e3, q[m * 999 / 1000].took / 1e3, q[m - 1].took / 1e3, firsts, (long long)(lastfirst ? lastfirst - (all - begin) : 0) / 1000, late, d[nd * 99 / 100].took / 1e3, d[nd - 1].took / 1e3);
    qsort(q, m, sizeof *q, by_there);
    int blind = 0; for (int i = 0; i < nt; i++) blind += w[i].blind;
    size_t over = 0; for (size_t i = 0; i < m; i++) over += q[i].there > 300000;
    printf("THERE p50 %.1f p99 %.1f p99.9 %.1f max %.1f ms, %zu over 300 ms, %d without a time\n", q[m / 2].there / 1e3, q[m * 99 / 100].there / 1e3, q[m * 999 / 1000].there / 1e3, q[m - 1].there / 1e3, over, blind);
    static const int at[] = {1, 2, 5, 10, 20, 50, 100, 150, 200, 250, 300, 350, 400, 500, 600, 800, 100000}; size_t in[17] = {0};
    for (size_t i = 0; i < m; i++) for (int k = 0; k < 17; k++) if (q[i].there < at[k] * 1000LL) { in[k]++; break; }
    { enum { B = 60 }; size_t in100[B] = {0}, first100[B] = {0}, all100[B] = {0}; /* when they came, from the moment that all were connected */
      for (size_t i = 0; i < m; i++) { int64_t b = (q[i].from + q[i].there - (all - begin)) / 100000; if (b < 0) b = 0; if (b >= B) b = B - 1; all100[b]++; if (q[i].there > 300000) { in100[b]++; first100[b] += !q[i].nth; } }
      printf("WHEN over 300 ms (first ones of a connection among them) of all in that tenth of a second:"); for (int b = 0; b < B; b++) if (in100[b]) printf(" %.1f s: %zu (%zu) of %zu;", b / 10.0, in100[b], first100[b], all100[b]); printf("\n"); }
    printf("SPREAD of them, in ms:"); for (int k = 0; k < 17; k++) printf(" <%d: %.1f%%", at[k], in[k] * 100.0 / m); printf("\n");
    free(q); free(d); }
  if (getenv("BRIEF")) return 0;
  printf("answers %zu, bad %d, connections without any answer %d, the oldest open question is %lld ms old\n", n, bad, never, (long long)oldest / 1000);
  qsort(r, n, sizeof *r, by_end);
  int step = 200000;
  printf("%8s %8s %8s %8s %8s %8s %8s\n", "until ms", "answers", "p50", "p99", "max", "firsts", "p99 but firsts");
  for (size_t i = 0; i < n;) {
    int64_t until = (r[i].from + r[i].took) / step * step + step;
    size_t k = i; int firsts = 0;
    while (k < n && r[k].from + r[k].took < until) firsts += !r[k++].nth;
    size_t m = k - i;
    rec *c = malloc(m * sizeof *c); memcpy(c, r + i, m * sizeof *c); qsort(c, m, sizeof *c, by_took);
    rec *d = malloc(m * sizeof *d); size_t nd = 0;
    for (size_t q = 0; q < m; q++) if (c[q].nth) d[nd++] = c[q];
    printf("%8lld %8zu %8.1f %8.1f %8.1f %8d %8.1f\n", (long long)until / 1000, m, c[m / 2].took / 1e3, c[m * 99 / 100].took / 1e3, c[m - 1].took / 1e3, firsts, nd ? d[nd * 99 / 100].took / 1e3 : 0);
    free(c); free(d); i = k;
  }
  /* Who are the slowest one in a hundred? */
  qsort(r, n, sizeof *r, by_took);
  int *seen = calloc(conns, sizeof(int)), who = 0, first = 0; int hist[8] = {0};
  for (size_t i = n * 99 / 100; i < n; i++) { if (!seen[r[i].conn]++) who++; first += !r[i].nth; hist[r[i].nth < 7 ? r[i].nth : 7]++; }
  printf("p50 %.1f p90 %.1f p99 %.1f p99.9 %.1f max %.1f ms\n", r[n / 2].took / 1e3, r[n * 9 / 10].took / 1e3, r[n * 99 / 100].took / 1e3, r[n * 999 / 1000].took / 1e3, r[n - 1].took / 1e3);
  printf("the slowest hundredth: %zu answers of %d connections, %d the first of theirs; by their number:", n - n * 99 / 100, who, first);
  for (int i = 0; i < 8; i++) printf(" %d", hist[i]);
  printf("\n");
  /* how many answers each connection got: does everybody get as much? */
  int32_t *got = calloc(conns, sizeof *got); int most = 0;
  for (size_t i = 0; i < n; i++) { int g = ++got[r[i].conn]; if (g > most) most = g; }
  printf("answers for each connection (how many had so many):"); int *h = calloc(most + 1, sizeof(int));
  for (int i = 0; i < conns; i++) h[got[i]]++;
  for (int i = 0; i <= most; i++) if (h[i] * 200 > conns) printf(" %d:%d", i, h[i]);
  printf("\n");
}
