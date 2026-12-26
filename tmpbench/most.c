#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/tcp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec * 1e-9; }
static long ticks(int pid) { char p[64], b[1024], *q; long u = -1, s = 0; snprintf(p, 64, "/proc/%d/stat", pid); FILE *f = fopen(p, "r"); if (!f) return -1;
  if (fgets(b, sizeof b, f) && (q = strrchr(b, ')'))) sscanf(q + 1, " %*c %*d %*d %*d %*d %*d %*u %*u %*u %*u %*u %ld %ld", &u, &s); fclose(f); return u + s; }
/* a new client, whose first byte is answered: its descriptor, or -1 (how: 1 connect, 2 closed or reset, 3 no answer in 2 s) */
static int g_how, g_err;
static int one(int port, int nth) {
  int c = socket(AF_INET, SOCK_STREAM, 0), on = 1;
  struct sockaddr_in a = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(0x7f000002 + nth / 20000)}, b = {.sin_family = AF_INET, .sin_port = htons(port), .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
  struct timeval two = {2, 0};
  if (c < 0) { g_how = 9; g_err = errno; return -1; }
  setsockopt(c, SOL_SOCKET, SO_LINGER, &(struct linger){1, 0}, sizeof(struct linger)); /* no TIME_WAIT for the next server */
  setsockopt(c, IPPROTO_IP, 24, &on, sizeof on); /* IP_BIND_ADDRESS_NO_PORT */
  setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, &two, sizeof two); setsockopt(c, SOL_SOCKET, SO_SNDTIMEO, &two, sizeof two);
  if (bind(c, (void *)&a, sizeof a) || connect(c, (void *)&b, sizeof b)) { g_how = 1; g_err = errno; close(c); return -1; }
  char m[64] = {1}; errno = 0;
  ssize_t n = send(c, m, 64, MSG_NOSIGNAL); if (n == 64) n = recv(c, m, 64, MSG_WAITALL);
  if (n != 64) { g_err = errno; g_how = n < 0 && errno == EAGAIN ? 3 : 2; close(c); return -1; }
  return c;
}
int main(int n, char **v) {
  int port = atoi(v[1]), pid = atoi(v[2]), want = atoi(v[3]), got = 0, *c = calloc(want, 4), i = 0;
  struct rlimit l; getrlimit(RLIMIT_NOFILE, &l); l.rlim_cur = l.rlim_max; setrlimit(RLIMIT_NOFILE, &l);
  double t = now();
  for (; i < want && (c[i] = one(port, i)) >= 0; i++) got++;
  printf("  served %d of %d in %.1f s", got, want, now() - t);
  if (got < want) {
    printf("; then %s, errno %d", g_how == 1 ? "connect fails" : g_how == 2 ? "closed at once" : g_how == 3 ? "no answer in 2 s" : "client out of descriptors", g_err);
    long was = ticks(pid); sleep(1); printf("; server %s, %ld ms of processor in 1 s", was < 0 ? "GONE" : "alive", (ticks(pid) - was) * 10);
    int more = 0; for (int k = 0; k < 3; k++) if (one(port, i + k) >= 0) more++;
    for (int k = 0; k < 1000 && k < got; k++) close(c[k]);
    sleep(1); int again = 0; for (int k = 0; k < 500; k++) { if (one(port, k) >= 0) again++; else if (g_how == 3) break; }
    char m[64] = {1}; int old = got > 1000 && send(c[got - 1], m, 64, MSG_NOSIGNAL) == 64 && recv(c[got - 1], m, 64, MSG_WAITALL) == 64;
    printf("; 3 more: %d served; after 1000 left: %d of 500 new ones served, an old one %s", more, again, old ? "still served" : "NOT served");
  }
  puts(""); return 0;
}
