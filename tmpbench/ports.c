/* Does a socket for both kinds at `::` get a port that an IPv4 socket has already, and who hears then what comes by IPv4? */
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
static int64_t now_us(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (int64_t)t.tv_sec * 1000000 + t.tv_nsec / 1000; }
static int four(int kind, uint32_t ip, int port, int *got) {
  int fd = socket(AF_INET, kind, 0);
  struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons((uint16_t)port), .sin_addr.s_addr = htonl(ip)};
  socklen_t n = sizeof a;
  if (fd < 0) return -errno;
  if (bind(fd, (struct sockaddr *)&a, sizeof a)) { int e = errno; close(fd); return -e; }
  getsockname(fd, (struct sockaddr *)&a, &n);
  if (got) *got = ntohs(a.sin_port);
  if (kind == SOCK_STREAM) listen(fd, 16);
  return fd;
}
static int both(int kind, int port, int *got) {
  int fd = socket(AF_INET6, kind, 0), no = 0;
  struct sockaddr_in6 a = {.sin6_family = AF_INET6, .sin6_port = htons((uint16_t)port)};
  socklen_t n = sizeof a;
  if (fd < 0) return -errno;
  setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &no, sizeof no);
  if (bind(fd, (struct sockaddr *)&a, sizeof a)) { int e = errno; close(fd); return -e; }
  getsockname(fd, (struct sockaddr *)&a, &n);
  if (got) *got = ntohs(a.sin6_port);
  if (kind == SOCK_STREAM) listen(fd, 16);
  return fd;
}
static int hears(int fd) { return poll(&(struct pollfd){.fd = fd, .events = POLLIN}, 1, 300) == 1; }
static void who(int kind, int port, int ipv4, int dual) {
  int c = socket(AF_INET, kind, 0);
  struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons((uint16_t)port), .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
  int r = kind == SOCK_STREAM ? connect(c, (struct sockaddr *)&a, sizeof a) : (int)sendto(c, "x", 1, 0, (struct sockaddr *)&a, sizeof a);
  int e = r < 0 ? errno : 0, x = hears(ipv4), y = hears(dual);
  printf("    what is sent to 127.0.0.1:%d (%s): the IPv4 one hears %d, the one at :: hears %d\n", port, r < 0 ? strerror(e) : "sent", x, y);
  close(c);
}
enum { MOST = 3000 };
static int fds[MOST], at[65536];
static void look(int kind, uint32_t ip, const char *what) {
  int n = 0, port, hit = 0, tries = 0, dual = -1;
  memset(at, 0, sizeof at);
  for (; n < MOST; n++) { if ((fds[n] = four(kind, ip, 0, &port)) < 0) { printf("    only %d: %s\n", n, strerror(-fds[n])); break; } at[port] = fds[n]; }
  int first = 0, once = 0;
  for (; tries < 20000; tries++) {
    int fd = both(kind, 0, &port);
    if (fd < 0) { printf("    :: refused: %s\n", strerror(-fd)); break; }
    if (at[port]) { hit++; if (!first) first = tries + 1; if (!once++) { dual = fd; who(kind, port, at[port], fd); int again; close(fd); again = both(kind, port, NULL); printf("    asked for that very port, :: gets: %s\n", again < 0 ? strerror(-again) : "it"); if (again >= 0) close(again); continue; } }
    close(fd);
  }
  (void)dual;
  printf("%s, %s: %d sockets, :: got the port of one of them %d times of %d, the first time at %d\n", kind == SOCK_STREAM ? "TCP" : "UDP", what, n, hit, tries, first);
  for (int i = 0; i < n; i++) close(fds[i]);
  /* the other way round: the ones at `::` are there first */
  memset(at, 0, sizeof at);
  for (n = 0; n < MOST; n++) { if ((fds[n] = both(kind, 0, &port)) < 0) break; at[port] = fds[n]; }
  for (tries = hit = 0; tries < 20000; tries++) {
    int fd = four(kind, ip, 0, &port);
    if (fd < 0) { printf("    IPv4 refused: %s\n", strerror(-fd)); break; }
    if (at[port]) { if (!hit++) who(kind, port, fd, at[port]); }
    close(fd);
  }
  printf("%s, %s: %d sockets at ::, an IPv4 one got the port of one of them %d times of %d\n", kind == SOCK_STREAM ? "TCP" : "UDP", what, n, hit, tries);
  for (int i = 0; i < n; i++) close(fds[i]);
}
static void slow(void) { /* how long something takes over loopback, one way */
  int port, s = four(SOCK_DGRAM, INADDR_LOOPBACK, 0, &port), c = socket(AF_INET, SOCK_DGRAM, 0);
  struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons((uint16_t)port), .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
  int64_t all = 0, most = 0; int at_once = 0;
  char x;
  for (int i = 0; i < 100; i++) {
    int64_t t = now_us();
    sendto(c, "x", 1, 0, (struct sockaddr *)&a, sizeof a);
    if (recv(s, &x, 1, MSG_DONTWAIT) == 1) { at_once++; continue; }
    if (!hears(s)) { printf("    lost one\n"); continue; }
    t = now_us() - t; all += t; if (t > most) most = t;
    recv(s, &x, 1, 0);
  }
  printf("a datagram over loopback: %d of 100 were there as soon as the send had returned; the others took %lld us, %lld at most\n", at_once, (long long)(all / (at_once < 100 ? 100 - at_once : 1)), (long long)most);
  close(s); close(c);
}
int main(int argc, char **argv) {
  setvbuf(stdout, NULL, _IOLBF, 0);
  struct rlimit l;
  getrlimit(RLIMIT_NOFILE, &l); l.rlim_cur = l.rlim_max < 10240 ? l.rlim_max : 10240; setrlimit(RLIMIT_NOFILE, &l);
  if (argc > 1 && !strcmp(argv[1], "slow")) { slow(); return 0; }
  if (argc > 1 && !strcmp(argv[1], "hold")) { /* so many IPv4 ones, for so many seconds */
    int n = 0, want = atoi(argv[2]);
    while (n < want && four(SOCK_DGRAM, INADDR_LOOPBACK, 0, NULL) >= 0) n++;
    printf("holds %d\n", n); sleep((unsigned)atoi(argv[3])); return 0;
  }
  look(SOCK_DGRAM, INADDR_LOOPBACK, "127.0.0.1"); look(SOCK_DGRAM, INADDR_ANY, "0.0.0.0");
  look(SOCK_STREAM, INADDR_LOOPBACK, "127.0.0.1"); look(SOCK_STREAM, INADDR_ANY, "0.0.0.0");
  return 0;
}
