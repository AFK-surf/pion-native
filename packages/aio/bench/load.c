// The clients, and the numbers. Everything stays on 127.0.0.1. README.md explains the line it prints.
// load <port> <connections> <seconds> <server cpus> <client cpus> <client threads> -- <server> <arguments...>
#include "sys.h"

#include <sched.h>
#include <signal.h>
#include <sys/wait.h>
enum { M = 64 };
static atomic_int phase, answered, held; // held: who was answered once waits until everybody was
static _Atomic int64_t t_half, t_all;
static int port, conns, nthr;
static cpu_set_t ccpu;
static pid_t srvpid;
typedef struct {
  int n;
  uint64_t done;
  uint32_t *lat;
  uint64_t nlat;
  int ep;
  int *fds;
  int64_t *t0;
  char *seen, *got;
} th;
static void cpus(const char *s, cpu_set_t *c) {
  CPU_ZERO(c);
  char *d = strdup(s);
  for (char *p = strtok(d, ","); p; p = strtok(0, ",")) CPU_SET(atoi(p), c);
  free(d);
}
static void *client(void *v) {
  th *t = v;
  sched_setaffinity(0, sizeof ccpu, &ccpu);
  struct epoll_event ev[256];
  char b[M];
  memset(b, 'x', M);
  uint64_t cap = 1 << 20;
  t->lat = malloc(cap * 4);
  for (int i = 0; i < t->n; i++) {
    t->t0[i] = now_ns();
    if (write(t->fds[i], b, M) != M) DIE("write");
  }
  // RATE: requests a second of all threads together; answered connections wait
  // their turn in a ring.
  double rate = getenv("RATE") ? atof(getenv("RATE")) / nthr : 0;
  int *q = calloc((size_t)conns + 1, 4);
  int qh = 0, ql = 0;
  int64_t next = now_ns();
  int was = atomic_load(&held);
  while (atomic_load(&phase) < 2) {
    int k = epoll_wait(t->ep, ev, 256, ql ? 0 : 100);
    int on = atomic_load(&phase) == 1;
    if (was && !atomic_load(&held)) {
      was = 0;
      next = now_ns();
      for (int i = 0; i < t->n; i++) {
        if (t->seen[i] != 2) continue;
        t->seen[i] = 1;
        if (rate) {
          q[(qh + ql++) % (conns + 1)] = i;
          continue;
        }
        t->t0[i] = now_ns();
        if (write(t->fds[i], b, M) != M) DIE("write");
      }
    }
    for (int j = 0; j < k; j++) {
      int i = ev[j].data.fd;
      ssize_t n = read(t->fds[i], b, M);
      if (n != M) {
        fprintf(stderr, "short %zd %s\n", n, strerror(errno));
        kill(srvpid, SIGKILL);
        exit(1);
      }
      int64_t now = now_ns();
      if (!t->seen[i]) {
        t->seen[i] = 1;
        int a = atomic_fetch_add(&answered, 1) + 1;
        if (a == conns / 2) atomic_store(&t_half, now);
        if (a == conns) atomic_store(&t_all, now);
        if (was) {
          t->seen[i] = 2;
          continue;
        }
      }
      if (on) t->got[i] = 1;
      if (on) t->lat[t->done++ & (cap - 1)] = (uint32_t)(now - t->t0[i]);
      if (rate) {
        q[(qh + ql++) % (conns + 1)] = i;
        continue;
      }
      t->t0[i] = now;
      if (write(t->fds[i], b, M) != M) DIE("write");
    }
    int64_t now = now_ns();
    if (rate && !was) {
      if (next < now - 5000000) next = now - 5000000;
      while (ql && next <= now) {
        int i = q[qh];
        qh = (qh + 1) % (conns + 1);
        ql--;
        next += (int64_t)(1e9 / rate);
        t->t0[i] = now_ns();
        if (write(t->fds[i], b, M) != M) DIE("write");
      }
    }
  }
  t->nlat = t->done < cap ? t->done : cap;
  return 0;
}
static th *T;
static void *late(void *v) {
  sched_setaffinity(0, sizeof ccpu, &ccpu);
  struct sockaddr_in in = {
      .sin_family = AF_INET, .sin_port = htons((uint16_t)port), .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
  char b[M];
  memset(b, 'x', M);
  int one = 1;
  for (int i = atoi(getenv("BASE")) + (int)(long)v; i < conns; i += 3) {
    th *x = &T[i % nthr];
    int k = i / nthr, s = socket(AF_INET, SOCK_STREAM, 0);
    x->t0[k] = now_ns();
    if (s < 0 || connect(s, (void *)&in, sizeof in)) DIE("late");
    setsockopt(s, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    x->fds[k] = s;
    struct epoll_event e = {.events = EPOLLIN, .data.fd = k};
    epoll_ctl(x->ep, EPOLL_CTL_ADD, s, &e);
    if (write(s, b, M) != M) DIE("write");
  }
  return 0;
}
static double stat_of(const char *file, const char *pre, const char *name) {
  char a[8192], b[8192];
  FILE *f = fopen(file, "r");
  double r = -1;
  size_t pl = strlen(pre);
  while (f && fgets(a, sizeof a, f) && fgets(b, sizeof b, f))
    if (!strncmp(a, pre, pl) && a[pl] == ':') {
      char *x, *y, *p = strtok_r(a, " \n", &x), *q = strtok_r(b, " \n", &y);
      while (p && q) {
        if (!strcmp(p, name)) r = atof(q);
        p = strtok_r(0, " \n", &x);
        q = strtok_r(0, " \n", &y);
      }
    }
  if (f) fclose(f);
  return r;
}
static void net(double *o) {
  o[0] = stat_of("/proc/net/snmp", "Tcp", "OutSegs");
  o[1] = stat_of("/proc/net/netstat", "TcpExt", "DelayedACKs");
  o[2] = stat_of("/proc/net/netstat", "TcpExt", "TCPPureAcks");
}
static int cmp(const void *a, const void *b) {
  uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;
  return x < y ? -1 : x > y;
}
int64_t cpu_ns(clockid_t c) {
  struct timespec t;
  if (clock_gettime(c, &t)) return 0;
  return t.tv_sec * 1000000000LL + t.tv_nsec;
}
static long proc_of(int pid, const char *k) {
  char f[64], l[256];
  snprintf(f, sizeof f, "/proc/%d/status", pid);
  FILE *x = fopen(f, "r");
  long r = -1;
  while (x && fgets(l, sizeof l, x))
    if (!strncmp(l, k, strlen(k))) r = atol(l + strlen(k));
  if (x) fclose(x);
  return r;
}
int main(int c, char **v) {
  if (c < 9) return 2;
  port = atoi(v[1]);
  conns = atoi(v[2]);
  double secs = atof(v[3]);
  nthr = atoi(v[6]);
  if (nthr > conns) nthr = conns;
  cpus(v[5], &ccpu);
  signal(SIGPIPE, SIG_IGN);
  int pp[2];
  if (pipe(pp)) DIE("pipe");
  pid_t pid = fork();
  if (!pid) {
    cpu_set_t s;
    cpus(v[4], &s);
    sched_setaffinity(0, sizeof s, &s);
    char x;
    close(pp[1]);
    if (read(pp[0], &x, 1) < 0) _exit(1);
    close(pp[0]);
    {
      int z = open("/dev/null", O_WRONLY);
      dup2(z, 1);
    }
    execv(v[8], v + 8);
    _exit(127);
  }
  srvpid = pid;
  close(pp[0]);
  if (write(pp[1], "x", 1) != 1) DIE("pipe");
  close(pp[1]);
  struct sockaddr_in in = {
      .sin_family = AF_INET, .sin_port = htons((uint16_t)port), .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
  th *t = calloc((size_t)nthr, sizeof *t);
  int one = 1;
  for (int i = 0; i < nthr; i++) {
    t[i].fds = calloc((size_t)conns, 4);
    t[i].t0 = calloc((size_t)conns, 8);
    t[i].seen = calloc((size_t)conns, 1);
    t[i].got = calloc((size_t)conns, 1);
    t[i].ep = epoll_create1(0);
  }
  int64_t conn0 = 0;
  int early = getenv("BASE") ? atoi(getenv("BASE")) : conns;
  for (int i = 0; i < early; i++) {
    if (i == 1) conn0 = now_ns();
    int s, tries = 0;
    for (;;) {
      s = socket(AF_INET, SOCK_STREAM, 0);
      if (s < 0) DIE("socket");
      if (!connect(s, (void *)&in, sizeof in)) break;
      close(s);
      if (++tries > 500) DIE("connect");
      usleep(10000);
    }
    setsockopt(s, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    th *x = &t[i % nthr];
    x->fds[x->n] = s;
    struct epoll_event e = {.events = EPOLLIN, .data.fd = x->n++};
    epoll_ctl(x->ep, EPOLL_CTL_ADD, s, &e);
  }
  int base = getenv("BASE") ? atoi(getenv("BASE")) : 0;
  int64_t begin = now_ns();
  fprintf(stderr, "BEGIN %.1f connect %.1f\n", begin / 1e6, (begin - conn0) / 1e6);
  int hold = getenv("HOLD") ? atoi(getenv("HOLD")) : 0;
  atomic_store(&held, hold > 0);
  pthread_t p[64];
  for (int i = 0; i < nthr; i++) pthread_create(&p[i], 0, client, &t[i]);
  pthread_t q[3];
  if (base) {
    usleep(200000);
    begin = now_ns();
    T = t;
    for (long i = 0; i < 3; i++) pthread_create(&q[i], 0, late, (void *)i);
  }
  for (; hold > 0 && atomic_load(&answered) < conns; hold -= 10) usleep(10000);
  atomic_store(&held, 0);
  usleep(getenv("WARM") ? atoi(getenv("WARM")) * 1000 : 300000);
  clockid_t ck;
  if (clock_getcpuclockid(pid, &ck)) DIE("clock");
  int64_t w0 = now_ns(), c0 = cpu_ns(ck);
  double n0[3], n1[3];
  net(n0);
  int came = atomic_load(&answered);
  atomic_store(&phase, 1);
  usleep((useconds_t)(secs * 1e6));
  atomic_store(&phase, 2);
  int64_t w1 = now_ns(), c1 = cpu_ns(ck);
  net(n1);
  uint64_t done = 0, nl = 0;
  int none = conns;
  for (int i = 0; i < nthr; i++) {
    pthread_join(p[i], 0);
    done += t[i].done;
    for (int j = 0; j < conns; j++) none -= t[i].got[j];
    nl += t[i].nlat;
  }
  uint32_t *all = malloc((nl + 1) * 4);
  uint64_t k = 0;
  for (int i = 0; i < nthr; i++) {
    memcpy(all + k, t[i].lat, t[i].nlat * 4);
    k += t[i].nlat;
  }
  qsort(all, nl, 4, cmp);
  long rss = proc_of(pid, "VmRSS:"), pte = proc_of(pid, "VmPTE:"), nt = proc_of(pid, "Threads:");
  int st;
  int dead = waitpid(pid, &st, WNOHANG);
  kill(pid, SIGKILL);
  if (!dead) waitpid(pid, &st, 0);
  if (dead || !done) {
    fprintf(stderr, "server died or did nothing\n");
    return 1;
  }
  printf("rps %.0f p50us %.0f p99us %.0f cpu%% %.0f ns/req %.0f segs/req %.2f "
         "delack/req %.3f rssK %ld pteK %ld thr %ld "
         "half %.0f all %.0f in %d none %d maxus %.0f\n",
         done / ((w1 - w0) / 1e9), all[nl / 2] / 1e3, all[nl * 99 / 100] / 1e3, 100.0 * (c1 - c0) / (w1 - w0),
         (double)(c1 - c0) / done, (n1[0] - n0[0]) / done, (n1[1] - n0[1]) / done, rss, pte, nt,
         t_half ? (t_half - begin) / 1e6 : -1, t_all ? (t_all - begin) / 1e6 : -1, came, none, nl ? all[nl - 1] / 1e3 : -1);
  return 0;
}
